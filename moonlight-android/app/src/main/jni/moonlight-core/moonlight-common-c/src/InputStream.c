#include "Limelight-internal.h"
#include "StreamGuards.h"
#include "InputHeld.h"
#include "InputLatest.h"

// §LAT-2D（dev）：見 Limelight.h 的 LiSetRelativeMouseUnreliable
static volatile bool RelativeMouseUnreliable = false;
void LiSetRelativeMouseUnreliable(bool unreliable) {
    RelativeMouseUnreliable = unreliable;
}

// §LAT-2D：累計位移滑鼠（見 Limelight.h 的 LiSetRelativeMouseCumulative）。累計值只在輸入執行緒裡更新（握 batchedInputMutex）
static volatile bool RelativeMouseCumulative = false;
static uint32_t RelCumX, RelCumY, RelCumSeq;
void LiSetRelativeMouseCumulative(bool cumulative) {
    RelativeMouseCumulative = cumulative;
}

#ifdef VIPLE_MPQUIC
#include "QuicTransport.h"

// §M01-C：輸入送失敗時「壓制 connectionTerminated」與 inputSendThread
// wait／resume 的 log 節流。條件放寬到「QUIC fallback 可用」後，Wi-Fi 斷線
// 期間每筆送失敗都會走這條路（每筆 4 行 log），不節流會洗版。
// 前 3 次照印，之後每 5 s 彙總一次（印出總次數與上次印出後略過的次數）。
// 計數器跨執行緒無鎖，只影響 log 取樣，無害。
typedef struct _M01C_LOG_THROTTLE {
    unsigned int total;
    unsigned int skipped;
    uint64_t lastLogMs;
} M01C_LOG_THROTTLE;

static M01C_LOG_THROTTLE inputSendFailLogThrottle;
static M01C_LOG_THROTTLE inputWaitLogThrottle;

// 回傳 true 表示這次要印；*skippedOut 為上次印出後略過的次數
static bool m01cLogThrottleShouldLog(M01C_LOG_THROTTLE* t, unsigned int* skippedOut) {
    uint64_t nowMs = PltGetMillis();

    t->total++;
    if (t->total <= 3 || nowMs - t->lastLogMs >= 5000) {
        *skippedOut = t->skipped;
        t->skipped = 0;
        t->lastLogMs = nowMs;
        return true;
    }
    t->skipped++;
    return false;
}

// §M01-C：送失敗且 QUIC fallback 可用時的壓制 log（取代舊的「during QUIC
// failover」文字——新條件下多半根本沒有 failover）。
static void logInputSendFailSuppressed(const char* path, int err) {
    unsigned int skipped;
    int sockErr = (int)LastSocketError();

    if (m01cLogThrottleShouldLog(&inputSendFailLogThrottle, &skipped)) {
        Limelog("[VIPLE-MPQUIC] §Q-ENET-GRACE: input %s send failed — ENet unavailable, "
                "QUIC fallback alive — suppressing connectionTerminated "
                "(err=%d sockErr=%d, §M01-C count=%u, +%u since last log)\n",
                path, err, sockErr, inputSendFailLogThrottle.total, skipped);
    }
}
#endif

static SOCKET inputSock = INVALID_SOCKET;
static unsigned char currentAesIv[16];
static volatile bool initialized;  // §REVIEW-1111（第二輪）：送出執行緒在等待迴圈裡讀、別的執行緒寫
static bool encryptedControlStream;
static bool needsBatchedScroll;
static int batchedScrollDelta;
static PPLT_CRYPTO_CONTEXT cryptoContext;

static LINKED_BLOCKING_QUEUE packetQueue;
static LINKED_BLOCKING_QUEUE packetHolderFreeList;
static PLT_THREAD inputSendThread;

static float absCurrentPosX;
static float absCurrentPosY;

// Limited by number of bits in activeGamepadMask
#define MAX_GAMEPADS 16

// Accelerometer and gyro
#define MAX_MOTION_EVENTS 2

static uint8_t currentPenButtonState;
static uint8_t currentPenToolType;

#define CLAMP(val, min, max) (((val) < (min)) ? (min) : (((val) > (max)) ? (max) : (val)))

#define MAX_INPUT_PACKET_SIZE 128
#define INPUT_STREAM_TIMEOUT_SEC 10

#define MAX_QUEUED_INPUT_PACKETS 150

#define PAYLOAD_SIZE(x) BE32((x)->packet.header.size)
#define PACKET_SIZE(x) (PAYLOAD_SIZE(x) + sizeof(uint32_t))

// Matches Win32 WHEEL_DELTA definition
#define LI_WHEEL_DELTA 120

// If we try to send more than one stylus or mouse motion event
// per millisecond, we'll wait a little bit to try to batch with
// the next one. This batching wait paradoxically _decreases_
// effective input latency by avoiding packet queuing in ENet.
#define MOUSE_BATCHING_INTERVAL_MS 1
#define PEN_BATCHING_INTERVAL_MS 1

// GFE only: how long to wait for earlier key events to be acknowledged before sending text
#define GFE_TEXT_WAIT_MAX_MS 500

// Don't batch up/down/cancel events
#define TOUCH_EVENT_IS_BATCHABLE(x) ((x) == LI_TOUCH_EVENT_HOVER || (x) == LI_TOUCH_EVENT_MOVE)

// Contains input stream packets
typedef struct _PACKET_HOLDER {
    LINKED_BLOCKING_QUEUE_ENTRY entry;
    uint32_t enetPacketFlags;
    uint8_t channelId;

    // The union must be the last member since we abuse the NV_UNICODE_PACKET
    // text field to store variable length data which gets split before being
    // sent to the host.
    union {
        NV_INPUT_HEADER header;
        NV_KEYBOARD_PACKET keyboard;
        NV_REL_MOUSE_MOVE_PACKET mouseMoveRel;
        SS_REL_MOUSE_CUM_PACKET mouseMoveRelCum;  // §LAT-2D
        NV_ABS_MOUSE_MOVE_PACKET mouseMoveAbs;
        NV_MOUSE_BUTTON_PACKET mouseButton;
        NV_CONTROLLER_PACKET controller;
        NV_MULTI_CONTROLLER_PACKET multiController;
        NV_SCROLL_PACKET scroll;
        SS_HSCROLL_PACKET hscroll;
        NV_HAPTICS_PACKET haptics;
        SS_TOUCH_PACKET touch;
        SS_PEN_PACKET pen;
        SS_CONTROLLER_ARRIVAL_PACKET controllerArrival;
        SS_CONTROLLER_TOUCH_PACKET controllerTouch;
        SS_CONTROLLER_MOTION_PACKET controllerMotion;
        SS_CONTROLLER_BATTERY_PACKET controllerBattery;
        SS_SC_HID_INPUT_PACKET scHidInput;
        SS_SC_HID_FEATURE_PACKET scHidFeature;
        NV_UNICODE_PACKET unicode;
    } packet;
} PACKET_HOLDER, *PPACKET_HOLDER;

static PLT_MUTEX batchedInputMutex;
// §INPUT-RESEND-HELD：保護 heldInputs 與「更新記錄＋放進佇列」的原子順序。
// 鎖序固定：heldInputMutex → batchedInputMutex，沒有任何一條路反過來。
static PLT_MUTEX heldInputMutex;
static INPUT_HELD_STATE heldInputs;

// §REVIEW-1224 P5-2：手把軸值與絕對座標滑鼠改走不可靠傳送（規則在 InputLatest.h）。只有輸入送出執行緒碰 latestInputs。
// 只給「整條控制連線都加密」的 Sunshine 系 host 用：更早的協定拿前一個手把封包的密文當下一個的 IV，掉一包後面全部解不開；
// GFE 沒有測過（sendMessageEnet 對它也一律改成可靠）。host 端不必改，封包內容不變，舊版 host 也一樣。
static INPUT_LATEST_STATE latestInputs;
static bool latestInputsUnreliable;
static bool forgetSentPads;  // 控制連線重連過：host 的手把狀態已經歸零，下一筆要可靠（batchedInputMutex 保護）
static struct {
    unsigned int unreliable, edges, confirms;
} latestInputStats;
static PPACKET_HOLDER currentQueuedControllerPacket[MAX_GAMEPADS];
static struct {
    float x, y, z;
    bool dirty; // Update ready to send (queued packet holder in packetQueue)
} currentGamepadSensorState[MAX_GAMEPADS][MAX_MOTION_EVENTS];
static struct {
    int deltaX, deltaY;
    bool dirty; // Update ready to send (queued packet holder in packetQueue)
} currentRelativeMouseState;
static struct {
    int x, y;
    int width, height;
    bool dirty; // Update ready to send (queued packet holder in packetQueue)
} currentAbsoluteMouseState;

// Initializes the input stream
int initializeInputStream(void) {
    memcpy(currentAesIv, StreamConfig.remoteInputAesIv, sizeof(currentAesIv));

    // Set a high maximum queue size limit to ensure input isn't dropped
    // while the input send thread is blocked for short periods.
    LbqInitializeLinkedBlockingQueue(&packetQueue, MAX_QUEUED_INPUT_PACKETS);
    LbqInitializeLinkedBlockingQueue(&packetHolderFreeList, MAX_QUEUED_INPUT_PACKETS);

    cryptoContext = PltCreateCryptoContext();
    encryptedControlStream = APP_VERSION_AT_LEAST(7, 1, 431);

    // FIXME: Unsure if this is exactly right, but it's probably good enough.
    //
    // GFE 3.13.1.30 is not using NVVHCI for mouse/keyboard (and is confirmed unaffected)
    // GFE 3.15.0.164 seems to be the first release using NVVHCI for mouse/keyboard
    //
    // Sunshine also uses SendInput() so it's not affected either.
    needsBatchedScroll = APP_VERSION_AT_LEAST(7, 1, 409) && !IS_SUNSHINE();
    batchedScrollDelta = 0;

    currentPenButtonState = 0;
    currentPenToolType = 0;

    // Start with the virtual mouse centered
    absCurrentPosX = absCurrentPosY = 0.5f;

    memset(currentGamepadSensorState, 0, sizeof(currentGamepadSensorState));
    memset(&currentRelativeMouseState, 0, sizeof(currentRelativeMouseState));
    RelCumX = RelCumY = RelCumSeq = 0;  // §LAT-2D：每個 session 從 0 開始累計
    memset(&currentAbsoluteMouseState, 0, sizeof(currentAbsoluteMouseState));
    memset(currentQueuedControllerPacket, 0, sizeof(currentQueuedControllerPacket));
    inputHeldReset(&heldInputs);  // §INPUT-RESEND-HELD：新場次清空按鍵記錄
    inputLatestReset(&latestInputs);
    latestInputsUnreliable = encryptedControlStream && IS_SUNSHINE();
    forgetSentPads = false;
    memset(&latestInputStats, 0, sizeof(latestInputStats));
    PltCreateMutex(&batchedInputMutex);
    PltCreateMutex(&heldInputMutex);

#ifdef VIPLE_MPQUIC
    // §M01-C：log 節流計數每場 session 重新開始（前 3 次照印要對每場都成立）
    memset(&inputSendFailLogThrottle, 0, sizeof(inputSendFailLogThrottle));
    memset(&inputWaitLogThrottle, 0, sizeof(inputWaitLogThrottle));
#endif

    return 0;
}

// Destroys and cleans up the input stream
void destroyInputStream(void) {
    PLINKED_BLOCKING_QUEUE_ENTRY entry, nextEntry;

    PltDestroyCryptoContext(cryptoContext);

    entry = LbqDestroyLinkedBlockingQueue(&packetQueue);

    while (entry != NULL) {
        nextEntry = entry->flink;

        // The entry is stored in the data buffer
        free(entry->data);

        entry = nextEntry;
    }

    entry = LbqDestroyLinkedBlockingQueue(&packetHolderFreeList);

    while (entry != NULL) {
        nextEntry = entry->flink;

        // The entry is stored in the data buffer
        free(entry->data);

        entry = nextEntry;
    }

    PltLockMutex(&batchedInputMutex);
    memset(currentQueuedControllerPacket, 0, sizeof(currentQueuedControllerPacket));
    PltUnlockMutex(&batchedInputMutex);

    PltLockMutex(&heldInputMutex);
    inputHeldReset(&heldInputs);
    PltUnlockMutex(&heldInputMutex);

    PltDeleteMutex(&heldInputMutex);
    PltDeleteMutex(&batchedInputMutex);
}

static int encryptData(unsigned char* plaintext, int plaintextLen,
                       unsigned char* ciphertext, int* ciphertextLen) {
    // Starting in Gen 7, AES GCM is used for encryption
    if (AppVersionQuad[0] >= 7) {
        if (!PltEncryptMessage(cryptoContext, ALGORITHM_AES_GCM, 0,
                               (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                               currentAesIv, sizeof(currentAesIv),
                               ciphertext, 16,
                               plaintext, plaintextLen,
                               &ciphertext[16], ciphertextLen)) {
            return -1;
        }

        // Increment the ciphertextLen to account for the tag
        *ciphertextLen += 16;
        return 0;
    }
    else {
        // PKCS7 padding may need to be added in-place, so we must copy this into a buffer
        // that can safely be modified.
        unsigned char paddedData[ROUND_TO_PKCS7_PADDED_LEN(MAX_INPUT_PACKET_SIZE)];

        memcpy(paddedData, plaintext, plaintextLen);

        // Prior to Gen 7, 128-bit AES CBC is used for encryption with each message padded
        // to the block size to ensure messages are not delayed within the cipher.
        return PltEncryptMessage(cryptoContext, ALGORITHM_AES_CBC, CIPHER_FLAG_PAD_TO_BLOCK_SIZE,
                                 (unsigned char*)StreamConfig.remoteInputAesKey, sizeof(StreamConfig.remoteInputAesKey),
                                 currentAesIv, sizeof(currentAesIv),
                                 NULL, 0,
                                 paddedData, plaintextLen,
                                 ciphertext, ciphertextLen) ? 0 : -1;
    }
}

static void freePacketHolder(PPACKET_HOLDER holder) {
    LC_ASSERT(holder->packet.header.size != 0);

    // Place the packet holder back into the free list if it's a standard size entry
    if (PACKET_SIZE(holder) > (int)sizeof(*holder) || LbqOfferQueueItem(&packetHolderFreeList, holder, &holder->entry) != LBQ_SUCCESS) {
        free(holder);
    }
}

static PPACKET_HOLDER allocatePacketHolder(int extraLength) {
    PPACKET_HOLDER holder;
    int err;

    // If we're using an extended packet holder, we can't satisfy
    // this allocation from the packet holder free list.
    if (extraLength > 0) {
        // We over-allocate here a bit since we're always adding sizeof(*holder),
        // but this is on purpose. It allows us assume we have a full holder even
        // if packetLength < sizeof(*holder) and put this allocation into the free
        // list.
        return malloc(sizeof(*holder) + extraLength);
    }

    // Grab an entry from the free list (if available)
    err = LbqPollQueueElement(&packetHolderFreeList, (void**)&holder);
    if (err == LBQ_SUCCESS) {
        return holder;
    }
    else if (err == LBQ_INTERRUPTED) {
        // We're shutting down. Don't bother allocating.
        return NULL;
    }
    else {
        LC_ASSERT(err == LBQ_NO_ELEMENT);

        // Otherwise we'll have to allocate
        return malloc(sizeof(*holder));
    }
}

// §REVIEW-1118B：送失敗時 QUIC fallback 只在 sendInputPacket 裡判一次。
// INPUT_SEND_WAIT_RECONNECT：沒呼叫 connectionTerminated，呼叫端要進重連等待。
// INPUT_SEND_TERMINATED：已經通知斷線，呼叫端要結束，不可再問一次 fallback。
// 兩次判斷中間 QUIC 斷線的話，會壓制斷線通知又直接把輸入執行緒結束。
enum {
    INPUT_SEND_OK = 0,
    INPUT_SEND_WAIT_RECONNECT = 1,
    INPUT_SEND_TERMINATED = 2
};

static int sendInputPacket(PPACKET_HOLDER holder, bool moreData) {
    SOCK_RET err;

    // On GFE 3.22, the entire control stream is encrypted (and support for separate RI encrypted)
    // has been removed. We send the plaintext packet through and the control stream code will do
    // the encryption.
    if (encryptedControlStream) {
        err = (SOCK_RET)sendInputPacketOnControlStream((unsigned char*)&holder->packet,
                                                        PACKET_SIZE(holder),
                                                        holder->channelId,
                                                        holder->enetPacketFlags,
                                                        moreData);
        if (err < 0) {
#ifdef VIPLE_MPQUIC
            // §M01-C：與 Fix R.3 同義——failover 進行中 *或* QUIC 活著就壓制。
            // 舊條件只看 quicIsFailoverActive()：Wi-Fi-only 單一路徑沒有
            // failover（failoverPromotedSlot 恆 -1），任何一次送失敗都會殺掉
            // session。上游那行 failed log 併入節流過的壓制 log。
            // §REVIEW-1118B：壓制與否只在這一次決定，用回傳值交給呼叫端。
            // §REVIEW-1204 U089#1：多連線還活著時也等重連（原本只看 QUIC，多連線的場次一送輸入就被結束）。
            if (isControlGraceAvailable()) {
                logInputSendFailSuppressed("control stream", (int)err);
                return INPUT_SEND_WAIT_RECONNECT;
            }
#endif
            Limelog("Input: sendInputPacketOnControlStream() failed: %d\n", (int) err);
            ListenerCallbacks.connectionTerminated(err);
            return INPUT_SEND_TERMINATED;
        }
    }
    else {
        char encryptedBuffer[MAX_INPUT_PACKET_SIZE];
        uint32_t encryptedSize;
        uint32_t encryptedLengthPrefix;

        // Encrypt the message into the output buffer while leaving room for the length
        encryptedSize = sizeof(encryptedBuffer) - sizeof(encryptedLengthPrefix);
        err = encryptData((unsigned char*)&holder->packet, PACKET_SIZE(holder),
            (unsigned char*)&encryptedBuffer[sizeof(encryptedLengthPrefix)], (int*)&encryptedSize);
        if (err != 0) {
            Limelog("Input: Encryption failed: %d\n", (int)err);
            ListenerCallbacks.connectionTerminated(err);
            return INPUT_SEND_TERMINATED;
        }

        // Prepend the length to the message
        encryptedLengthPrefix = BE32(encryptedSize);
        memcpy(&encryptedBuffer[0], &encryptedLengthPrefix, sizeof(encryptedLengthPrefix));

        if (AppVersionQuad[0] < 5) {
            // Send the encrypted payload
            err = send(inputSock, (const char*) encryptedBuffer,
                (int) (encryptedSize + sizeof(encryptedLengthPrefix)), 0);
            if (err <= 0) {
#ifdef VIPLE_MPQUIC
                // §M01-C：同上（Gen < 5 的 GFE 不會有 QUIC，實務上不會走進壓制分支）
                // §REVIEW-1118B：壓制與否只在這一次決定，用回傳值交給呼叫端。
                if (isControlGraceAvailable()) {
                    logInputSendFailSuppressed("TCP", (int)err);
                    return INPUT_SEND_WAIT_RECONNECT;
                }
#endif
                Limelog("Input: send() failed: %d\n", (int) LastSocketError());
                ListenerCallbacks.connectionTerminated(LastSocketFail());
                return INPUT_SEND_TERMINATED;
            }
        }
        else {
            // For reasons that I can't understand, NVIDIA decides to use the last 16
            // bytes of ciphertext in the most recent game controller packet as the IV for
            // future encryption. I think it may be a buffer overrun on their end but we'll have
            // to mimic it to work correctly.
            if (AppVersionQuad[0] >= 7 && encryptedSize >= 16 + sizeof(currentAesIv)) {
                memcpy(currentAesIv,
                       &encryptedBuffer[4 + encryptedSize - sizeof(currentAesIv)],
                       sizeof(currentAesIv));
            }

            err = (SOCK_RET)sendInputPacketOnControlStream((unsigned char*) encryptedBuffer,
                                                            (int)(encryptedSize + sizeof(encryptedLengthPrefix)),
                                                            holder->channelId,
                                                            holder->enetPacketFlags,
                                                            moreData);
            if (err < 0) {
#ifdef VIPLE_MPQUIC
                // §M01-C：同上（failover 進行中 或 QUIC 活著就壓制）
                // §REVIEW-1118B：壓制與否只在這一次決定，用回傳值交給呼叫端。
                if (isControlGraceAvailable()) {
                    logInputSendFailSuppressed("control stream", (int)err);
                    return INPUT_SEND_WAIT_RECONNECT;
                }
#endif
                Limelog("Input: sendInputPacketOnControlStream() failed: %d\n", (int) err);
                ListenerCallbacks.connectionTerminated(err);
                return INPUT_SEND_TERMINATED;
            }
        }
    }

    return INPUT_SEND_OK;
}

static void floatToNetfloat(float in, netfloat out) {
    if (IS_LITTLE_ENDIAN()) {
        memcpy(out, &in, sizeof(in));
    }
    else {
        uint8_t* inb = (uint8_t*)&in;
        out[0] = inb[3];
        out[1] = inb[2];
        out[2] = inb[1];
        out[3] = inb[0];
    }
}

// §REVIEW-1224 P5-2：把這一格最後送出的狀態用可靠封包再送一次。回傳 sendInputPacket 的結果；沒送出去時那一格仍是待補送，
// 重連後會再來一次。
static int sendLatestConfirm(int slot) {
    PACKET_HOLDER confirm;
    int sendResult;

    memset(&confirm, 0, sizeof(confirm));
    confirm.enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;
    if (slot == INPUT_LATEST_ABS_MOUSE) {
        confirm.channelId = CTRL_CHANNEL_MOUSE;
        confirm.packet.mouseMoveAbs = latestInputs.absMouse;
    }
    else {
        confirm.channelId = (uint8_t)(CTRL_CHANNEL_GAMEPAD_BASE + slot);
        confirm.packet.multiController = latestInputs.pads[slot];
    }

    // 不用 moreData：下一筆可能被合併掉而沒有送出，這一筆就會留在 ENet 的佇列裡
    sendResult = sendInputPacket(&confirm, false);
    if (sendResult == INPUT_SEND_OK) {
        latestInputs.pending[slot] = false;
        latestInputStats.confirms++;
    }
    return sendResult;
}

// Input thread proc
static void inputSendThreadProc(void* context) {
    SOCK_RET err;
    PPACKET_HOLDER holder;
    uint32_t multiControllerMagicLE;
    uint32_t relMouseMagicLE;
    int sendResult;
#ifdef VIPLE_MPQUIC
    // §REVIEW-1204 U089#1：控制連線斷掉那一刻正要送的可靠輸入（按鍵、手把狀態），重連之後先補送，免得放開的按鍵在主機上卡住
    PPACKET_HOLDER resendHolder = NULL;
#endif

    if (AppVersionQuad[0] >= 5) {
        multiControllerMagicLE = LE32(MULTI_CONTROLLER_MAGIC_GEN5);
        relMouseMagicLE = LE32(MOUSE_MOVE_REL_MAGIC_GEN5);
    }
    else {
        multiControllerMagicLE = LE32(MULTI_CONTROLLER_MAGIC);
        relMouseMagicLE = LE32(MOUSE_MOVE_REL_MAGIC);
    }

    uint64_t lastMousePacketTime = 0;
    uint64_t lastPenPacketTime = 0;

    while (!PltIsThreadInterrupted(&inputSendThread)) {
        bool resending = false;

#ifdef VIPLE_MPQUIC
        if (resendHolder != NULL) {
            holder = resendHolder;
            resendHolder = NULL;
            resending = true;
        }
        else
#endif
        {
            // §REVIEW-1224 P5-2：每一圈都先看有沒有到期要補送的，不能只在佇列空下來時看（別的輸入可能一直在送）
            int waitMs;
            int dueSlot = inputLatestNextDue(&latestInputs, PltGetMillis(), &waitMs);
            if (dueSlot >= 0) {
                sendResult = sendLatestConfirm(dueSlot);
                if (sendResult == INPUT_SEND_OK) {
                    continue;
                }
#ifdef VIPLE_MPQUIC
                if (sendResult == INPUT_SEND_WAIT_RECONNECT) {
                    goto enet_input_reconnect_wait;
                }
#endif
                return;
            }

            if (waitMs < 0) {
                err = LbqWaitForQueueElement(&packetQueue, (void**)&holder);
            }
            else {
                err = LbqWaitForQueueElementTimed(&packetQueue, (void**)&holder, waitMs);
                if (err == LBQ_NO_ELEMENT) {
                    continue;  // 期限到了，回到上面補送
                }
            }
            if (err != LBQ_SUCCESS) {
                return;
            }
        }

        // §REVIEW-1224 P5-2：指標位置還沒確認送到時，同一個 channel 的其他滑鼠輸入（按鍵、捲動、相對移動）要排在它後面，
        // 否則位置那一筆掉了，按下去的會是舊位置。先補一筆可靠的，ENet 就會保證順序。
        if (latestInputs.pending[INPUT_LATEST_ABS_MOUSE] && holder->channelId == CTRL_CHANNEL_MOUSE &&
                holder->packet.header.magic != LE32(MOUSE_MOVE_ABS_MAGIC)) {
            sendResult = sendLatestConfirm(INPUT_LATEST_ABS_MOUSE);
            if (sendResult != INPUT_SEND_OK) {
#ifdef VIPLE_MPQUIC
                if (sendResult == INPUT_SEND_WAIT_RECONNECT) {
                    resendHolder = holder;  // 這一筆還沒送，重連後接著送
                    goto enet_input_reconnect_wait;
                }
#endif
                freePacketHolder(holder);
                return;
            }
        }

        // If it's a multi-controller packet, latch it by clearing currentQueuedControllerPacket.
        // This will prevent another thread from batching additional data into it while we're
        // trying to send it.
        if (holder->packet.header.magic == multiControllerMagicLE) {
            short controllerNumber = LE16(holder->packet.multiController.controllerNumber);

            PltLockMutex(&batchedInputMutex);

            // It's possible that the enqueuing code already moved on to batching into a new
            // packet because something (like a button change) forced it to end the batch.
            // We only need to stop batching into the current packet we're sending here, so
            // it's fine if the input code continues to update a later packet concurrently.
            if (holder == currentQueuedControllerPacket[controllerNumber]) {
                currentQueuedControllerPacket[controllerNumber] = NULL;
            }
            if (forgetSentPads) {
                forgetSentPads = false;
                inputLatestForgetAllPads(&latestInputs);
            }

            PltUnlockMutex(&batchedInputMutex);

            // §REVIEW-1224 P5-2：只有軸值變的那一筆不保證送達。重送的是上次沒送出去的可靠封包，維持可靠
            if (latestInputsUnreliable) {
                bool reliable = resending ||
                                inputLatestPadIsEdge(&latestInputs, controllerNumber, &holder->packet.multiController);
                holder->enetPacketFlags = reliable ? ENET_PACKET_FLAG_RELIABLE : 0;
                inputLatestPadSent(&latestInputs, controllerNumber, &holder->packet.multiController, reliable, PltGetMillis());
                if (reliable) {
                    latestInputStats.edges++;
                }
                else {
                    latestInputStats.unreliable++;
                }
            }
        }
        // §REVIEW-1224 P5-2：host 收到宣告會重新配置這支手把，之後的第一筆狀態要可靠
        else if (holder->packet.header.magic == LE32(SS_CONTROLLER_ARRIVAL_MAGIC)) {
            inputLatestForgetPad(&latestInputs, holder->packet.controllerArrival.controllerNumber);
        }
        // If it's a relative mouse move packet, we can do batching
        else if (holder->packet.header.magic == relMouseMagicLE) {
            uint64_t now = PltGetMillis();

            // Delay for batching if required
            if (now < lastMousePacketTime + MOUSE_BATCHING_INTERVAL_MS) {
                flushInputOnControlStream();
                PltSleepMs((int)(lastMousePacketTime + MOUSE_BATCHING_INTERVAL_MS - now));
                now = PltGetMillis();
            }

            PltLockMutex(&batchedInputMutex);

            // §REVIEW-1119：配置 holder 的空窗，或這 1 ms 批次睡眠裡，位移可能已經被送完或正負抵銷。
            // 這裡仍送的話，累計模式會白發兩包、傳統模式會把下一筆真的移動多擋 1 ms。
            if (currentRelativeMouseState.deltaX == 0 && currentRelativeMouseState.deltaY == 0) {
                currentRelativeMouseState.dirty = false;
                PltUnlockMutex(&batchedInputMutex);
                freePacketHolder(holder);
                continue;
            }

            // §LAT-2D：host 支援時改送累計位移（不保證送達、每筆送兩份）：掉一個由下一個或另一份補回，不必等 ACK
            if (RelativeMouseCumulative && encryptedControlStream) {
                RelCumX += (uint32_t)currentRelativeMouseState.deltaX;
                RelCumY += (uint32_t)currentRelativeMouseState.deltaY;
                currentRelativeMouseState.deltaX = 0;
                currentRelativeMouseState.deltaY = 0;
                RelCumSeq++;
                holder->packet.mouseMoveRelCum.header.size = BE32(sizeof(SS_REL_MOUSE_CUM_PACKET) - sizeof(uint32_t));
                holder->packet.mouseMoveRelCum.header.magic = LE32(SS_MOUSE_MOVE_REL_CUM_MAGIC);
                holder->packet.mouseMoveRelCum.seq = LE32(RelCumSeq);
                holder->packet.mouseMoveRelCum.cumX = (int32_t)LE32(RelCumX);
                holder->packet.mouseMoveRelCum.cumY = (int32_t)LE32(RelCumY);
                holder->enetPacketFlags = ENET_PACKET_FLAG_UNSEQUENCED;
                currentRelativeMouseState.dirty = false;
                PltUnlockMutex(&batchedInputMutex);

                // VipleStream REVIEW-1111 (round 2): the first copy must be flushed on its own. With moreData=true it
                // only got queued, and ENet then packed both copies into ONE datagram - losing that datagram lost both,
                // so the second copy bought nothing.
                // §REVIEW-1118B：第一筆失敗就不再送第二筆。要不要進重連等待只看這一筆的回傳，不再重問 QUIC。
                sendResult = sendInputPacket(holder, false);
                if (sendResult == INPUT_SEND_OK) {
                    // §REVIEW-1119：第二份是冗餘。第一份已經送出，第二份只是暫時失敗就去睡 100 ms，
                    // 會把鍵盤、手把一起停住。通道真的斷了，下一筆的第一份會自己進重連等待。
                    int secondResult = sendInputPacket(holder, false);
                    if (secondResult == INPUT_SEND_TERMINATED) {
                        freePacketHolder(holder);
                        return;
                    }
                }
                if (sendResult != INPUT_SEND_OK) {
                    freePacketHolder(holder);
#ifdef VIPLE_MPQUIC
                    if (sendResult == INPUT_SEND_WAIT_RECONNECT) {
                        goto enet_input_reconnect_wait;
                    }
#endif
                    return;
                }
                lastMousePacketTime = now;
                freePacketHolder(holder);
                continue;
            }

            // Send as many packets as it takes to get the entire delta through
            while (currentRelativeMouseState.deltaX != 0 || currentRelativeMouseState.deltaY != 0) {
                bool more = false;

                if (currentRelativeMouseState.deltaX < INT16_MIN) {
                    holder->packet.mouseMoveRel.deltaX = BE16(INT16_MIN);
                    currentRelativeMouseState.deltaX -= INT16_MIN;
                    more = true;
                }
                else if (currentRelativeMouseState.deltaX > INT16_MAX) {
                    holder->packet.mouseMoveRel.deltaX = BE16(INT16_MAX);
                    currentRelativeMouseState.deltaX -= INT16_MAX;
                    more = true;
                }
                else {
                    holder->packet.mouseMoveRel.deltaX = BE16(currentRelativeMouseState.deltaX);
                    currentRelativeMouseState.deltaX = 0;
                }

                if (currentRelativeMouseState.deltaY < INT16_MIN) {
                    holder->packet.mouseMoveRel.deltaY = BE16(INT16_MIN);
                    currentRelativeMouseState.deltaY -= INT16_MIN;
                    more = true;
                }
                else if (currentRelativeMouseState.deltaY > INT16_MAX) {
                    holder->packet.mouseMoveRel.deltaY = BE16(INT16_MAX);
                    currentRelativeMouseState.deltaY -= INT16_MAX;
                    more = true;
                }
                else {
                    holder->packet.mouseMoveRel.deltaY = BE16(currentRelativeMouseState.deltaY);
                    currentRelativeMouseState.deltaY = 0;
                }

                // Don't hold the batching lock while we're doing network I/O
                PltUnlockMutex(&batchedInputMutex);

                // Encrypt and send the split packet
                // §REVIEW-1118B：成敗只看 sendInputPacket 的回傳，不再重問 QUIC fallback。
                sendResult = sendInputPacket(holder, more);
                if (sendResult != INPUT_SEND_OK) {
                    freePacketHolder(holder);
#ifdef VIPLE_MPQUIC
                    if (sendResult == INPUT_SEND_WAIT_RECONNECT) {
                        // §REVIEW-1103：跳去重連等待前要清 dirty，否則 LiSendMouseMoveEvent
                        // 看到 dirty 只累加 delta、不再排封包，重連後相對滑鼠整場不動。
                        // §REVIEW-1215 R078：不修——這一筆已經從狀態扣掉的位移（累計模式則是已經併進 RelCum 的那一筆）
                        // 在這裡丟掉、重連後不補送。重連至少要等 500 ms，補送會讓游標在連線回來時突然跳一段早就過時的位移；
                        // 累計模式下一次移動送出的累計值本來就含這一段。這也屬於輸入封包的送出行為，不動。
                        PltLockMutex(&batchedInputMutex);
                        currentRelativeMouseState.dirty = false;
                        PltUnlockMutex(&batchedInputMutex);
                        goto enet_input_reconnect_wait; // §M01-C
                    }
#endif
                    return;
                }

                PltLockMutex(&batchedInputMutex);
            }

            // The state change is no longer pending
            currentRelativeMouseState.dirty = false;

            PltUnlockMutex(&batchedInputMutex);

            lastMousePacketTime = now;

            // We sent everything we needed in the loop above, so we can just free the
            // holder of the original packet and wait for another input event.
            freePacketHolder(holder);
            continue;
        }
        // If it's an absolute mouse move packet, we should only send the latest
        else if (holder->packet.header.magic == LE32(MOUSE_MOVE_ABS_MAGIC)) {
            uint64_t now = PltGetMillis();

            // Delay for batching if required
            if (now < lastMousePacketTime + MOUSE_BATCHING_INTERVAL_MS) {
                flushInputOnControlStream();
                PltSleepMs((int)(lastMousePacketTime + MOUSE_BATCHING_INTERVAL_MS - now));
                now = PltGetMillis();
            }

            PltLockMutex(&batchedInputMutex);

            // Populate the packet with the latest state
            holder->packet.mouseMoveAbs.x = BE16(currentAbsoluteMouseState.x);
            holder->packet.mouseMoveAbs.y = BE16(currentAbsoluteMouseState.y);

            // There appears to be a rounding error in GFE's scaling calculation which prevents
            // the cursor from reaching the far edge of the screen when streaming at smaller
            // resolutions with a higher desktop resolution (like streaming 720p with a desktop
            // resolution of 1080p, or streaming 720p/1080p with a desktop resolution of 4K).
            // Subtracting one from the reference dimensions seems to work around this issue.
            holder->packet.mouseMoveAbs.width = BE16(currentAbsoluteMouseState.width - 1);
            holder->packet.mouseMoveAbs.height = BE16(currentAbsoluteMouseState.height - 1);

            // The state change is no longer pending
            currentAbsoluteMouseState.dirty = false;

            PltUnlockMutex(&batchedInputMutex);

            lastMousePacketTime = now;

            // §REVIEW-1224 P5-2：每一筆都是完整座標，掉了由下一筆或停下來之後的補送蓋過
            if (latestInputsUnreliable) {
                holder->enetPacketFlags = 0;
                inputLatestAbsMouseSent(&latestInputs, &holder->packet.mouseMoveAbs, false, now);
                latestInputStats.unreliable++;
            }
        }
        // If it's a pen packet, we should only send the latest move or hover events
        else if (holder->packet.header.magic == LE32(SS_PEN_MAGIC) && TOUCH_EVENT_IS_BATCHABLE(holder->packet.pen.eventType)) {
            uint64_t now = PltGetMillis();

            // Delay for batching if required
            if (now < lastPenPacketTime + PEN_BATCHING_INTERVAL_MS) {
                flushInputOnControlStream();
                PltSleepMs((int)(lastPenPacketTime + PEN_BATCHING_INTERVAL_MS - now));
                now = PltGetMillis();
            }

            for (;;) {
                PPACKET_HOLDER penBatchHolder;

                // Peek at the next packet
                if (LbqPeekQueueElement(&packetQueue, (void**)&penBatchHolder) != LBQ_SUCCESS) {
                    break;
                }

                // If it's not a pen packet, we're done
                if (penBatchHolder->packet.header.magic != LE32(SS_PEN_MAGIC)) {
                    break;
                }

                // If the buttons, tool type, or event type is different, we cannot batch
                // §REVIEW-1223 U1（上游 f1cca2d）：筆尖與橡皮擦的切換也是狀態變化，不可合併掉
                if (holder->packet.pen.penButtons != penBatchHolder->packet.pen.penButtons ||
                    holder->packet.pen.toolType != penBatchHolder->packet.pen.toolType ||
                    holder->packet.pen.eventType != penBatchHolder->packet.pen.eventType) {
                    break;
                }

                // Remove the next packet
                if (LbqPollQueueElement(&packetQueue, (void**)&penBatchHolder) != LBQ_SUCCESS) {
                    break;
                }

                // Replace the current packet with the new one
                // §REVIEW-1118：按鍵變化那一筆是 RELIABLE。批次合併若只留後一筆（旗標可能是 0），按鍵變化就變成可丟棄。把舊封包的可靠旗標併進留下的那一筆。
                penBatchHolder->enetPacketFlags |= holder->enetPacketFlags;
                freePacketHolder(holder);
                holder = penBatchHolder;
            }

            lastPenPacketTime = now;
        }
        // If it's a motion packet, only send the latest for each sensor type
        else if (holder->packet.header.magic == LE32(SS_CONTROLLER_MOTION_MAGIC)) {
            uint8_t controllerNumber = holder->packet.controllerMotion.controllerNumber;
            uint8_t motionType = holder->packet.controllerMotion.motionType;

            LC_ASSERT(controllerNumber < MAX_GAMEPADS);
            // §REVIEW-1119：motionType 是 1-based。傳入 0 時 motionType-1 先提升成有號 int，
            // 結果是 -1，會讀寫 currentGamepadSensorState 的前一格。發行版 LC_ASSERT 是空的。
            if (motionType == 0 || motionType > MAX_MOTION_EVENTS) {
                freePacketHolder(holder);
                continue;
            }

            PltLockMutex(&batchedInputMutex);

            // LI_MOTION_TYPE_* values are 1-based, so we have to subtract 1 to index into our state array
            float x = currentGamepadSensorState[controllerNumber][motionType - 1].x;
            float y = currentGamepadSensorState[controllerNumber][motionType - 1].y;
            float z = currentGamepadSensorState[controllerNumber][motionType - 1].z;

            // Motion events are so rapid that we can just drop any events that are lost in transit,
            // but we will treat (0, 0, 0) as a special value for gyro events to allow clients to
            // reliably set the gyro to a null state when sensor events are halted due to focus loss
            // or similar client-side constraints.
            if (motionType == LI_MOTION_TYPE_GYRO && x == 0.0f && y == 0.0f && z == 0.0f) {
                holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;
            }
            else {
                holder->enetPacketFlags = 0;
            }

            // Populate the packet with the latest state
            floatToNetfloat(x, holder->packet.controllerMotion.x);
            floatToNetfloat(y, holder->packet.controllerMotion.y);
            floatToNetfloat(z, holder->packet.controllerMotion.z);

            // The state change is no longer pending
            currentGamepadSensorState[controllerNumber][motionType - 1].dirty = false;

            PltUnlockMutex(&batchedInputMutex);
        }
        // If it's a UTF-8 text packet, we may need to split it into a several packets to send
        else if (holder->packet.header.magic == LE32(UTF8_TEXT_EVENT_MAGIC)) {
            PACKET_HOLDER splitPacket;
            uint32_t totalLength = PAYLOAD_SIZE(holder) - sizeof(uint32_t);
            uint32_t i = 0;

            // HACK: This is a workaround for the fact that GFE doesn't appear to synchronize keyboard
            // and UTF-8 text events with each other. We need to make sure any previous keyboard events
            // have been processed prior to sending these UTF-8 events to avoid interference between
            // the two (especially with modifier keys).
            //
            // §REVIEW-1224 P5-6：Sunshine 系列的 host 把所有輸入放進同一條佇列、照到達順序執行，文字又和按鍵走同一個
            // channel（LiSendUtf8TextEvent），ENet 已經保證先後，不必等。等的這段時間滑鼠和手把也一起停；而且往返到
            // 100 ms 左右時路上永遠有一個定期 ping 還沒確認，這個迴圈要等到往返降下來才出得來。GFE 照舊等，加上時間上限。
            if (!IS_SUNSHINE()) {
                const uint64_t waitStartMs = PltGetMillis();

                flushInputOnControlStream();
                while (initialized && !PltIsThreadInterrupted(&inputSendThread) && isControlDataInTransit() &&
                       PltGetMillis() - waitStartMs < GFE_TEXT_WAIT_MAX_MS) {
                    PltSleepMs(10);
                }
                // §REVIEW-1119：stopInputStream 只清 initialized、不會 interrupt。
                // peer 仍連著且還有可靠資料在途時，只看 interrupt 會讓 join 一直睡。
                if (!initialized) {
                    freePacketHolder(holder);
                    return;
                }

                // Finally, sleep an additional 50 ms to allow the events to be processed by Windows
                PltSleepMs(50);
                if (!initialized) {
                    freePacketHolder(holder);
                    return;
                }
            }

            // We send each Unicode code point individually. This way we can always ensure they will
            // never straddle a packet boundary (which will cause a parsing error on the host).
            while (i < totalLength && initialized && !PltIsThreadInterrupted(&inputSendThread)) {
                uint32_t codePointLength;
                uint8_t firstByte = (uint8_t)holder->packet.unicode.text[i];
                if ((firstByte & 0x80) == 0x00) {
                    // 1 byte code point
                    codePointLength = 1;
                }
                else if ((firstByte & 0xE0) == 0xC0) {
                    // 2 byte code point
                    codePointLength = 2;
                }
                else if ((firstByte & 0xF0) == 0xE0) {
                    // 3 byte code point
                    codePointLength = 3;
                }
                else if ((firstByte & 0xF8) == 0xF0) {
                    // 4 byte code point
                    codePointLength = 4;
                }
                else {
                    Limelog("Invalid unicode code point starting byte: %02x\n", firstByte);
                    // §REVIEW-1119：前面的字元以 moreData 只入佇列。這裡直接 break 就不會 flush，要等下一筆輸入才送出。
                    if (i > 0) {
                        flushInputOnControlStream();
                    }
                    break;
                }

                if (i + codePointLength > totalLength) {
                    Limelog("Truncated UTF-8 code point in input packet\n");
                    // §REVIEW-1119：同上，截斷前已入佇列的字元要先送出去。
                    if (i > 0) {
                        flushInputOnControlStream();
                    }
                    break;
                }

                // Use the original packet as a template and fixup to send one code point at a time
                splitPacket = *holder;
                splitPacket.packet.unicode.header.size = BE32(sizeof(uint32_t) + codePointLength);
                memcpy(splitPacket.packet.unicode.text, &holder->packet.unicode.text[i], codePointLength);

                // Encrypt and send the split packet
                // VipleStream REVIEW-1111 (round 2): "more data" must look past this whole code point. With i + 1 the
                // last character of a string ending in a multi-byte character (any CJK text) was queued but not
                // flushed until some other input came along.
                // §REVIEW-1118B：成敗只看 sendInputPacket 的回傳，不再重問 QUIC fallback。
                sendResult = sendInputPacket(&splitPacket, i + codePointLength < totalLength);
                if (sendResult != INPUT_SEND_OK) {
                    freePacketHolder(holder);
#ifdef VIPLE_MPQUIC
                    if (sendResult == INPUT_SEND_WAIT_RECONNECT) goto enet_input_reconnect_wait; // §M01-C
#endif
                    return;
                }

                i += codePointLength;
            }

            freePacketHolder(holder);
            continue;
        }

        // Encrypt and send the input packet
        // §REVIEW-1118B：成敗只看 sendInputPacket 的回傳，不再重問 QUIC fallback。
        sendResult = sendInputPacket(holder, LbqGetItemCount(&packetQueue) > 0);
        if (sendResult != INPUT_SEND_OK) {
#ifdef VIPLE_MPQUIC
            if (sendResult == INPUT_SEND_WAIT_RECONNECT) {
                if (holder->enetPacketFlags & ENET_PACKET_FLAG_RELIABLE) {
                    resendHolder = holder;  // 重連後先送這一筆（§REVIEW-1204 U089#1）
                }
                else {
                    freePacketHolder(holder);
                }
                goto enet_input_reconnect_wait; // §M01-C
            }
#endif
            freePacketHolder(holder);
            return;
        }

        freePacketHolder(holder);

#ifdef VIPLE_MPQUIC
        continue;  // 正常流程跳過 wait label
    enet_input_reconnect_wait:
        // §Q-ENET-RECONNECT v1.5.186 Fix I: inputSendThread 在 send
        // 失敗後不退出，等待 controlReceiveThread 重建 ENet 連線。
        // peer/client 變回 non-NULL 代表重連成功，繼續送封包。
        // §M01-C：進入條件放寬到「QUIC fallback 可用」後，Wi-Fi 斷線期間
        // 每筆送失敗都會來這裡一次；waiting／resumed 兩行跟著節流
        //（同一次 wait 的兩行要嘛都印、要嘛都不印）。
        {
            unsigned int waitLogSkipped = 0;
            bool waitLogged = m01cLogThrottleShouldLog(&inputWaitLogThrottle, &waitLogSkipped);
            if (waitLogged) {
                Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: inputSendThread waiting "
                        "for ENet reconnection... (§M01-C count=%u, +%u since last log)\n",
                        inputWaitLogThrottle.total, waitLogSkipped);
            }
            while (!PltIsThreadInterrupted(&inputSendThread)) {
                PltSleepMs(100);
                // §REVIEW-1103：stopInputStream 不會 interrupt 本執行緒（只 drain 佇列），
                // QUIC 已死且 ENet 連不回時這裡永遠不會 break → join 卡死整個 client。
                // initialized 在 stopInputStream 一開始就清掉；看到就直接結束，
                // 佇列剩下的封包由 destroyInputStream 釋放。
                if (!initialized) {
                    if (waitLogged) {
                        Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: inputSendThread "
                                "stopping during reconnect wait\n");
                    }
                    if (resendHolder != NULL) {
                        freePacketHolder(resendHolder);
                    }
                    return;
                }
                // §Q-INPUT-QUIC-ESCAPE-FIX (review batch 2)：加 QUIC 逃生
                // 條件。§Q-ENET-LOCAL-PUBLISH-FIX 之後，重連嘗試期間全域
                // peer/client 維持 NULL（舊版 racy 提前發布意外提供了
                // liveness）——若 ENet 反覆連不上（介面 UP 但 47999 被擋、
                // 正是 R.3 場景），單靠 isEnetConnected() 會讓輸入凍結。
                // QUIC 活著就恢復送：break 後 sendInputPacket 走
                // sendMessageEnet 的 null-guard QUIC fallback（Fix K）；若
                // QUIC 又瞬時失敗，會回到本 wait，行為收斂、不忙轉。
                bool enetUp = isEnetConnected();
                if (enetUp || quicIsConnected()) {
                    if (waitLogged) {
                        Limelog("[VIPLE-MPQUIC] §Q-ENET-RECONNECT: inputSendThread "
                                "resumed (%s)\n",
                                enetUp ? "ENet reconnected" : "QUIC escape");
                    }
                    break;
                }
            }
        }
#endif
    }
}

// This function tells GFE that we support haptics and it should send rumble events to us
static int sendEnableHaptics(void) {
    PPACKET_HOLDER holder;
    int err;

    // Avoid sending this on earlier server versions, since they may terminate
    // the connection upon receiving an unexpected packet.
    if (!APP_VERSION_AT_LEAST(7, 1, 0)) {
        return 0;
    }

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_GENERIC;
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;
    holder->packet.haptics.header.size = BE32(sizeof(NV_HAPTICS_PACKET) - sizeof(uint32_t));
    holder->packet.haptics.header.magic = LE32(ENABLE_HAPTICS_MAGIC);
    holder->packet.haptics.enable = LE16(1);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

// Begin the input stream
int startInputStream(void) {
    int err;

    // After Gen 5, we send input on the control stream
    if (AppVersionQuad[0] < 5) {
        inputSock = connectTcpSocket(&RemoteAddr, AddrLen,
            35043, INPUT_STREAM_TIMEOUT_SEC);
        if (inputSock == INVALID_SOCKET) {
            return LastSocketFail();
        }

        enableNoDelay(inputSock);
    }

    err = PltCreateThread("InputSend", inputSendThreadProc, NULL, &inputSendThread);
    if (err != 0) {
        if (inputSock != INVALID_SOCKET) {
            closeSocket(inputSock);
            inputSock = INVALID_SOCKET;
        }
        return err;
    }

    // Allow input packets to be queued now
    initialized = true;

    // GFE will not send haptics events without this magic packet first
    sendEnableHaptics();

    return err;
}

// Stops the input stream
int stopInputStream(void) {
    // No more packets should be queued now
    initialized = false;
    LbqSignalQueueShutdown(&packetHolderFreeList);

    // Signal the input send thread to drain all pending
    // input packets before shutting down.
    LbqSignalQueueDrain(&packetQueue);
    PltJoinThread(&inputSendThread);

    if (latestInputStats.unreliable != 0) {
        Limelog("[VIPLE-INPUT] axes and pointer: unreliable=%u edges=%u confirms=%u\n",
                latestInputStats.unreliable, latestInputStats.edges, latestInputStats.confirms);
    }

    PltLockMutex(&batchedInputMutex);
    memset(currentQueuedControllerPacket, 0, sizeof(currentQueuedControllerPacket));
    PltUnlockMutex(&batchedInputMutex);

    if (inputSock != INVALID_SOCKET) {
        shutdownTcpSocket(inputSock);
    }

    if (inputSock != INVALID_SOCKET) {
        closeSocket(inputSock);
        inputSock = INVALID_SOCKET;
    }

    return 0;
}

// Send a mouse move event to the streaming machine
int LiSendMouseMoveEvent(short deltaX, short deltaY) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    if (deltaX == 0 && deltaY == 0) {
        return 0;
    }

    PltLockMutex(&batchedInputMutex);

    // Combine the previous deltas with the new one
    currentRelativeMouseState.deltaX += deltaX;
    currentRelativeMouseState.deltaY += deltaY;

    // Queue a packet holder if this is the only pending relative mouse event
    if (!currentRelativeMouseState.dirty) {
        // §REVIEW-1118B：dirty 代表佇列裡已經有 holder。配置在鎖外做，回到鎖內才入佇列，
        // 成功才把 dirty 設成真。若先設成真再入佇列失敗，另一條執行緒會只改位移就回傳成功，
        // 失敗的那條再清掉 dirty，最新的位移就沒有人送。
        PltUnlockMutex(&batchedInputMutex);

        holder = allocatePacketHolder(0);
        if (holder == NULL) {
            return -1;
        }

        holder->channelId = CTRL_CHANNEL_MOUSE;

        // TODO: Send this as unreliable sequenced when we have a delayed reliable retransmission thread
        // and protocol updates to allow us to determine which unreliable messages were dropped.
        // §LAT-2D（dev）：LiSetRelativeMouseUnreliable(true) 時改不保證送達（只給 A/B 量測）
        holder->enetPacketFlags = RelativeMouseUnreliable ? 0 : ENET_PACKET_FLAG_RELIABLE;

        holder->packet.mouseMoveRel.header.size = BE32(sizeof(NV_REL_MOUSE_MOVE_PACKET) - sizeof(uint32_t));
        if (AppVersionQuad[0] >= 5) {
            holder->packet.mouseMoveRel.header.magic = LE32(MOUSE_MOVE_REL_MAGIC_GEN5);
        }
        else {
            holder->packet.mouseMoveRel.header.magic = LE32(MOUSE_MOVE_REL_MAGIC);
        }

        // Remaining fields are set in the input thread based on the latest currentRelativeMouseState values

        PltLockMutex(&batchedInputMutex);
        // 等待配置時另一條執行緒可能已經排進佇列。持鎖檢查，避免排兩份。
        // §REVIEW-1119：也可能已經被送出執行緒消費完，dirty 回到 false、位移是 0。再排就會送出空包。
        if (!currentRelativeMouseState.dirty &&
                (currentRelativeMouseState.deltaX != 0 || currentRelativeMouseState.deltaY != 0)) {
            err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
            if (err == LBQ_SUCCESS) {
                currentRelativeMouseState.dirty = true;
                holder = NULL;
            }
            else {
                LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
                Limelog("Input queue reached maximum size limit\n");
            }
        }
        else {
            err = 0;
        }
        PltUnlockMutex(&batchedInputMutex);

        if (holder != NULL) {
            freePacketHolder(holder);
        }
    }
    else {
        // There's already a packet holder queued to send this event
        PltUnlockMutex(&batchedInputMutex);
        err = 0;
    }

    return err;
}

// Send a mouse position update to the streaming machine
int LiSendMousePositionEvent(short x, short y, short referenceWidth, short referenceHeight) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    PltLockMutex(&batchedInputMutex);

    // Overwrite the previous mouse location with the new one
    currentAbsoluteMouseState.x = x;
    currentAbsoluteMouseState.y = y;
    currentAbsoluteMouseState.width = referenceWidth;
    currentAbsoluteMouseState.height = referenceHeight;

    // Queue a packet holder if this is the only pending absolute mouse event
    if (!currentAbsoluteMouseState.dirty) {
        // §REVIEW-1118B：dirty 代表佇列裡已經有 holder。配置在鎖外做，回到鎖內才入佇列，
        // 成功才把 dirty 設成真。若先設成真再入佇列失敗，另一條執行緒會只改座標就回傳成功，
        // 失敗的那條再清掉 dirty，最新的座標就沒有人送。
        PltUnlockMutex(&batchedInputMutex);

        holder = allocatePacketHolder(0);
        if (holder == NULL) {
            return -1;
        }

        holder->channelId = CTRL_CHANNEL_MOUSE;

        // §REVIEW-1224 P5-2：這是預設值，輸入執行緒送出前會改成不可靠（latestInputsUnreliable）
        holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

        holder->packet.mouseMoveAbs.header.size = BE32(sizeof(NV_ABS_MOUSE_MOVE_PACKET) - sizeof(uint32_t));
        holder->packet.mouseMoveAbs.header.magic = LE32(MOUSE_MOVE_ABS_MAGIC);
        holder->packet.mouseMoveAbs.unused = 0;

        // Remaining fields are set in the input thread based on the latest currentAbsoluteMouseState values

        PltLockMutex(&batchedInputMutex);
        // 等待配置時另一條執行緒可能已經排進佇列。持鎖檢查，避免排兩份。
        if (!currentAbsoluteMouseState.dirty) {
            err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
            if (err == LBQ_SUCCESS) {
                currentAbsoluteMouseState.dirty = true;
                holder = NULL;
            }
            else {
                LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
                Limelog("Input queue reached maximum size limit\n");
            }
        }
        else {
            err = 0;
        }
        PltUnlockMutex(&batchedInputMutex);

        if (holder != NULL) {
            freePacketHolder(holder);
        }
    }
    else {
        // There's already a packet holder queued to send this event
        PltUnlockMutex(&batchedInputMutex);
        err = 0;
    }

    // This is not thread safe, but it's not a big deal because callers that want to
    // use LiSendRelativeMotionAsMousePositionEvent() must not mix these function
    // without synchronization (otherwise the state of the cursor on the host is
    // undefined anyway).
    // §REVIEW-1111（第二輪）：參考尺寸 ≤ 1 時不除以 0
    absCurrentPosX = sgAbsToFraction(x, referenceWidth);
    absCurrentPosY = sgAbsToFraction(y, referenceHeight);

    return err;
}

// Send a relative motion event using absolute position to the streaming machine
int LiSendMouseMoveAsMousePositionEvent(short deltaX, short deltaY, short referenceWidth, short referenceHeight) {
    // Convert the current position to be relative to the provided reference dimensions
    // §MOUSE-ABS-EDGE（§REVIEW-1204）：存入時除以「寬 - 1」，還原原本卻乘「寬」。游標貼右緣／下緣時還原成「寬」，
    // 往回移 1 格又被夾回最後一格，慢慢移就離不開邊緣（Android 的遠端桌面滑鼠模式）。還原與上限都改用「寬 - 1」。
    return LiSendMousePositionEvent((short)sgAbsMove(absCurrentPosX, deltaX, referenceWidth),
                                    (short)sgAbsMove(absCurrentPosY, deltaY, referenceHeight),
                                    referenceWidth, referenceHeight);
}

// §INPUT-RESEND-HELD：組封包＋放佇列但不拿 heldInputMutex，讓公開 API 與補送共用同一條路徑
// §REVIEW-1223 U1（上游 421bd74）：不修——還沒送出的滑鼠移動會把按鍵之後的位移也併進去，所以按下的位置可能差最後
// 1 ms 批次內的位移。改掉要把批次狀態搬進每個封包，累計位移（RelCum）與斷線重連的處理都得跟著重寫，換到的只有這 1 ms
static int sendMouseButtonEventUnlocked(char action, int button) {
    PPACKET_HOLDER holder;
    int err;

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_MOUSE;
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;
    holder->packet.mouseButton.header.size = BE32(sizeof(NV_MOUSE_BUTTON_PACKET) - sizeof(uint32_t));
    holder->packet.mouseButton.header.magic = (uint8_t)action;
    if (AppVersionQuad[0] >= 5) {
        holder->packet.mouseButton.header.magic++;
    }
    holder->packet.mouseButton.header.magic = LE32(holder->packet.mouseButton.header.magic);
    holder->packet.mouseButton.button = (uint8_t)button;

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

// Send a mouse button event to the streaming machine
int LiSendMouseButtonEvent(char action, int button) {
    int err;

    if (!initialized) {
        return -2;
    }

    // §INPUT-RESEND-HELD：更新記錄與放進佇列必須在同一次持鎖完成，避免「放開」排到補送的「按下」前面
    PltLockMutex(&heldInputMutex);
    if (action == BUTTON_ACTION_PRESS) {
        inputHeldMouseButton(&heldInputs, button, true);
    }
    else if (action == BUTTON_ACTION_RELEASE) {
        inputHeldMouseButton(&heldInputs, button, false);
    }
    err = sendMouseButtonEventUnlocked(action, button);
    PltUnlockMutex(&heldInputMutex);

    return err;
}

static int sendKeyboardEventUnlocked(short keyCode, char keyAction, char modifiers, char flags) {
    PPACKET_HOLDER holder;
    int err;

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_KEYBOARD;
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

    // For proper behavior, the MODIFIER flag must not be set on the modifier key down event itself
    // for the extended modifiers on the right side of the keyboard. If the MODIFIER flag is set,
    // GFE will synthesize an errant key down event for the non-extended key, causing that key to be
    // stuck down after the extended modifier key is raised. For non-extended keys, we must set the
    // MODIFIER flag for correct behavior.
    if (!IS_SUNSHINE()) {
        switch (keyCode & 0xFF) {
            case 0x5B: // VK_LWIN
            case 0x5C: // VK_RWIN
                // Any keyboard event with the META modifier flag is dropped by all known GFE versions.
                // This prevents us from sending shortcuts involving the meta key (Win+X, Win+Tab, etc).
                // The catch is that the meta key event itself would actually work if it didn't set its
                // own modifier flag, so we'll clear that here. This should be safe even if a new GFE
                // release comes out that stops dropping events with MODIFIER_META flag.
                modifiers &= ~MODIFIER_META;
                break;

            case 0xA0: // VK_LSHIFT
                modifiers |= MODIFIER_SHIFT;
                break;
            case 0xA1: // VK_RSHIFT
                modifiers &= ~MODIFIER_SHIFT;
                break;

            case 0xA2: // VK_LCONTROL
                modifiers |= MODIFIER_CTRL;
                break;
            case 0xA3: // VK_RCONTROL
                modifiers &= ~MODIFIER_CTRL;
                break;

            case 0xA4: // VK_LMENU
                modifiers |= MODIFIER_ALT;
                break;
            case 0xA5: // VK_RMENU
                modifiers &= ~MODIFIER_ALT;
                break;

            default:
                // No fixups
                break;
        }
    }

    holder->packet.keyboard.header.size = BE32(sizeof(NV_KEYBOARD_PACKET) - sizeof(uint32_t));
    holder->packet.keyboard.header.magic = LE32((uint32_t)keyAction);
    holder->packet.keyboard.flags = IS_SUNSHINE() ? flags : 0;
    holder->packet.keyboard.keyCode = LE16(keyCode);
    holder->packet.keyboard.modifiers = modifiers;
    holder->packet.keyboard.zero2 = 0;

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

// Send a key press event to the streaming machine
int LiSendKeyboardEvent2(short keyCode, char keyAction, char modifiers, char flags) {
    int err;

    if (!initialized) {
        return -2;
    }

    // §INPUT-RESEND-HELD：更新記錄與放進佇列同一次持鎖；就算放佇列失敗也保留記錄（記的是使用者的手）
    PltLockMutex(&heldInputMutex);
    if (keyAction == KEY_ACTION_DOWN) {
        inputHeldKeyDown(&heldInputs, keyCode, modifiers, flags);
    }
    else if (keyAction == KEY_ACTION_UP) {
        inputHeldKeyUp(&heldInputs, keyCode, flags);
    }
    err = sendKeyboardEventUnlocked(keyCode, keyAction, modifiers, flags);
    PltUnlockMutex(&heldInputMutex);

    return err;
}

int LiSendKeyboardEvent(short keyCode, char keyAction, char modifiers) {
    return LiSendKeyboardEvent2(keyCode, keyAction, modifiers, 0);
}

int LiSendUtf8TextEvent(const char *text, unsigned int length) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // VipleStream REVIEW-1111 (round 2): an empty text still queued a packet for nothing (on GFE it also stalls the
    // input queue for 50 ms), and a huge length turned negative in allocatePacketHolder(int) and overflowed the holder.
    if (text == NULL || length == 0) {
        return 0;
    }
    if (length > 65536) {
        return -1;
    }

    holder = allocatePacketHolder(length);
    if (holder == NULL) {
        return -1;
    }

    // §REVIEW-1223 U1（上游 4a95eb3）：和按鍵走同一個 channel。ENet 只保證同一個 channel 內的順序，分開走時
    // 文字若要重傳，後面按的鍵（例如 Enter）會先到
    holder->channelId = CTRL_CHANNEL_KEYBOARD;
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

    // Magic + string length
    holder->packet.unicode.header.size = BE32(sizeof(uint32_t) + length);
    holder->packet.unicode.header.magic = LE32(UTF8_TEXT_EVENT_MAGIC);
    memcpy(holder->packet.unicode.text, text, length);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

// §INPUT-RESEND-HELD：不拿 heldInputMutex 的手把封包組裝＋入佇列（內部照舊先拿 batchedInputMutex）
static int sendControllerEventUnlocked(short controllerNumber, short activeGamepadMask,
    int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
    short leftStickX, short leftStickY, short rightStickX, short rightStickY)
{
    PPACKET_HOLDER holder;
    int err = 0;
    bool enqueueHolder = false;

    // The batched input mutex protects against the enqueued packet being processed
    // and freed from underneath us when we're trying to update it.
    PltLockMutex(&batchedInputMutex);

    // Start with the currently enqueued controller packet (if any)
    holder = currentQueuedControllerPacket[controllerNumber];

    // Check that this current input is compatible with the current batch
    if (holder) {
        // We do not support batching with the legacy controller packet format
        LC_ASSERT(AppVersionQuad[0] > 3);

        // If this new packet has different button flags, end the batch to ensure the
        // host receives the exact axis values present at the time of the button press.
        // §REVIEW-1224 P5-2：扳機按下與完全放開也一樣，兩者之間不可合併掉（送出執行緒被擋住時，快速扣一下會整個不見）
        if (holder->packet.multiController.buttonFlags != LE16((short)buttonFlags) ||
            holder->packet.multiController.buttonFlags2 != (IS_SUNSHINE() ? LE16((short)(buttonFlags >> 16)) : 0) ||
            (holder->packet.multiController.leftTrigger == 0) != (leftTrigger == 0) ||
            (holder->packet.multiController.rightTrigger == 0) != (rightTrigger == 0)) {
            // Pretend there wasn't a currently queued controller packet
            holder = NULL;
        }
    }

    if (!holder) {
        // Because we're not using the currently queued packet, it's safe
        // to unlock here without having to worry about the input thread
        // touching our packet holder behind our back.
        PltUnlockMutex(&batchedInputMutex);

        holder = allocatePacketHolder(0);
        if (holder == NULL) {
            return -1;
        }

        // Send each controller on a separate channel
        holder->channelId = CTRL_CHANNEL_GAMEPAD_BASE + controllerNumber;

        // §REVIEW-1224 P5-2：這是預設值，輸入執行緒送出前會把只有軸值變的改成不可靠（latestInputsUnreliable）
        holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

        // Remember that we need to enqueue this holder since it's new
        enqueueHolder = true;

        // Reacquire the batched input mutex before making it visible to
        // the input thread by storing this in the input queue or in the
        // currentQueuedControllerPacket array.
        PltLockMutex(&batchedInputMutex);
    }

    if (AppVersionQuad[0] == 3) {
        // Generation 3 servers don't support multiple controllers so we send
        // the legacy packet
        holder->packet.controller.header.size = BE32(sizeof(NV_CONTROLLER_PACKET) - sizeof(uint32_t));
        holder->packet.controller.header.magic = LE32(CONTROLLER_MAGIC);
        holder->packet.controller.headerB = LE16(C_HEADER_B);
        holder->packet.controller.buttonFlags = LE16(buttonFlags);
        holder->packet.controller.leftTrigger = leftTrigger;
        holder->packet.controller.rightTrigger = rightTrigger;
        holder->packet.controller.leftStickX = LE16(leftStickX);
        holder->packet.controller.leftStickY = LE16(leftStickY);
        holder->packet.controller.rightStickX = LE16(rightStickX);
        holder->packet.controller.rightStickY = LE16(rightStickY);
        holder->packet.controller.tailA = LE32(C_TAIL_A);
        holder->packet.controller.tailB = LE16(C_TAIL_B);
    }
    else {
        // Generation 4+ servers support passing the controller number
        holder->packet.multiController.header.size = BE32(sizeof(NV_MULTI_CONTROLLER_PACKET) - sizeof(uint32_t));

        // On Gen 5 servers, the header code is decremented by one
        if (AppVersionQuad[0] >= 5) {
            holder->packet.multiController.header.magic = LE32(MULTI_CONTROLLER_MAGIC_GEN5);
        }
        else {
            holder->packet.multiController.header.magic = LE32(MULTI_CONTROLLER_MAGIC);
        }

        holder->packet.multiController.headerB = LE16(MC_HEADER_B);
        holder->packet.multiController.controllerNumber = LE16(controllerNumber);
        holder->packet.multiController.activeGamepadMask = LE16(activeGamepadMask);
        holder->packet.multiController.midB = LE16(MC_MID_B);
        holder->packet.multiController.buttonFlags = LE16((short)buttonFlags);
        holder->packet.multiController.leftTrigger = leftTrigger;
        holder->packet.multiController.rightTrigger = rightTrigger;
        holder->packet.multiController.leftStickX = LE16(leftStickX);
        holder->packet.multiController.leftStickY = LE16(leftStickY);
        holder->packet.multiController.rightStickX = LE16(rightStickX);
        holder->packet.multiController.rightStickY = LE16(rightStickY);
        holder->packet.multiController.tailA = LE16(MC_TAIL_A);
        holder->packet.multiController.buttonFlags2 = IS_SUNSHINE() ? LE16((short)(buttonFlags >> 16)) : 0;
        holder->packet.multiController.tailB = LE16(MC_TAIL_B);

    }

    // §REVIEW-1118B：持著 batchedInputMutex 入佇列，成功才發布指標。
    // 先發布再解鎖的話，另一條執行緒會看到還沒進佇列的 holder：按鍵不同時，後發生的
    // 放開可能比按下更早入佇列；佇列滿時又會把軸值寫進即將釋放的 holder 並回傳成功。
    // LbqOfferQueueItem 滿了立刻回傳、不會等待，也不會叫回輸入程式。送出執行緒是先
    // 取出並放開佇列鎖，之後才拿 batchedInputMutex，所以這裡先拿這把鎖再拿佇列鎖不會死結。
    // 多一次被叫醒後堵住，只發生在新 holder（按鍵變化）。軸值批次仍不入佇列。
    if (enqueueHolder) {
        err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
        if (err == LBQ_SUCCESS && AppVersionQuad[0] != 3) {
            currentQueuedControllerPacket[controllerNumber] = holder;
        }
        else if (err != LBQ_SUCCESS) {
            LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
            Limelog("Input queue reached maximum size limit\n");
        }
    }

    PltUnlockMutex(&batchedInputMutex);

    if (enqueueHolder && err != LBQ_SUCCESS) {
        // 指標沒發布，送出執行緒和其他生產端都看不到這個 holder。
        freePacketHolder(holder);
    }
    else if (!enqueueHolder) {
        // The packet holder we updated was already enqueued
        err = 0;
    }

    return err;
}

static int sendControllerEventInternal(short controllerNumber, short activeGamepadMask,
    int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
    short leftStickX, short leftStickY, short rightStickX, short rightStickY)
{
    int err;

    if (!initialized) {
        return -2;
    }

    // HACK: We previously used a short for the buttonFlags argument, but we switched to an
    // int to support additional buttons with Sunshine. Unfortunately, some clients still pass
    // a short, which gets sign extended to an int. This causes all the new button flags to be
    // set any time the user presses the Y button on their gamepad (since Y is 0x8000). To deal
    // with these clients, we will detect this condition by checking if the sign bit is set.
    // Since we know there's no valid button flag that uses the 31st bit, any case where the
    // input value is negative is an instance of bug so only the botton 16 bits are valid.
    if (controllerNumber < 0) {
        return -3;
    }

    if (buttonFlags < 0) {
        buttonFlags &= 0xFFFF;
    }

    if (!IS_SUNSHINE()) {
        // GFE only supports a maximum of 4 controllers
        controllerNumber %= 4;
        activeGamepadMask &= 0xF;

        // GFE doesn't support buttons that aren't present on an Xbox 360 controller,
        // so the extended button flags won't even be sent. For convenience, let's
        // map the MISC button to the SPECIAL (Guide) button. Some platforms reserve
        // the Guide button for OS functionality (Game Bar, Home button, etc.), so
        // this allows otherwise unused buttons to activate that functionality.
        if (buttonFlags & MISC_FLAG) {
            buttonFlags |= SPECIAL_FLAG;
        }
    }
    else {
        // Sunshine supports up to 16 (max number of bits in activeGamepadMask)
        controllerNumber %= MAX_GAMEPADS;
    }

    // §INPUT-RESEND-HELD：固定先拿 heldInputMutex、再拿 batchedInputMutex
    PltLockMutex(&heldInputMutex);
    inputHeldGamepad(&heldInputs, controllerNumber, activeGamepadMask, buttonFlags,
                     leftTrigger, rightTrigger, leftStickX, leftStickY, rightStickX, rightStickY);
    err = sendControllerEventUnlocked(controllerNumber, activeGamepadMask, buttonFlags,
                                      leftTrigger, rightTrigger,
                                      leftStickX, leftStickY, rightStickX, rightStickY);
    PltUnlockMutex(&heldInputMutex);

    return err;
}

// §INPUT-RESEND-HELD：控制連線重連成功後補送目前仍按著的輸入（僅 Sunshine）
int inputResendHeld(void) {
    INPUT_HELD_ITEM items[INPUT_HELD_MAX_ITEMS];
    int count;
    int sent = 0;

    if (!initialized || !IS_SUNSHINE()) {
        return 0;
    }

    PltLockMutex(&heldInputMutex);
    if (!initialized) {
        PltUnlockMutex(&heldInputMutex);
        return 0;
    }

    // §REVIEW-1224 P5-2：host 重連時把手把歸零了，和「上一次送出的」比不出邊緣，之後的第一筆一律可靠
    PltLockMutex(&batchedInputMutex);
    forgetSentPads = true;
    PltUnlockMutex(&batchedInputMutex);

    count = inputHeldList(&heldInputs, items, INPUT_HELD_MAX_ITEMS);
    if (count == 0) {
        PltUnlockMutex(&heldInputMutex);
        return 0;
    }

    for (int i = 0; i < count; i++) {
        int err = -1;
        switch (items[i].kind) {
            case INPUT_HELD_KEY:
                err = sendKeyboardEventUnlocked(items[i].u.key.keyCode,
                                                KEY_ACTION_DOWN,
                                                items[i].u.key.modifiers,
                                                items[i].u.key.flags);
                break;
            case INPUT_HELD_MOUSE_BUTTON:
                err = sendMouseButtonEventUnlocked(BUTTON_ACTION_PRESS,
                                                   items[i].u.mouseButton);
                break;
            case INPUT_HELD_GAMEPAD:
                err = sendControllerEventUnlocked(items[i].u.gamepad.controllerNumber,
                                                  items[i].u.gamepad.state.activeGamepadMask,
                                                  items[i].u.gamepad.state.buttonFlags,
                                                  items[i].u.gamepad.state.leftTrigger,
                                                  items[i].u.gamepad.state.rightTrigger,
                                                  items[i].u.gamepad.state.leftStickX,
                                                  items[i].u.gamepad.state.leftStickY,
                                                  items[i].u.gamepad.state.rightStickX,
                                                  items[i].u.gamepad.state.rightStickY);
                break;
            default:
                break;
        }
        if (err == 0) {
            sent++;
        }
    }

    PltUnlockMutex(&heldInputMutex);
    return sent;
}

// Send a controller event to the streaming machine
int LiSendControllerEvent(int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
    short leftStickX, short leftStickY, short rightStickX, short rightStickY)
{
    return sendControllerEventInternal(0, 0x1, buttonFlags, leftTrigger, rightTrigger,
        leftStickX, leftStickY, rightStickX, rightStickY);
}

// Send a controller event to the streaming machine
int LiSendMultiControllerEvent(short controllerNumber, short activeGamepadMask,
    int buttonFlags, unsigned char leftTrigger, unsigned char rightTrigger,
    short leftStickX, short leftStickY, short rightStickX, short rightStickY)
{
    return sendControllerEventInternal(controllerNumber, activeGamepadMask,
        buttonFlags, leftTrigger, rightTrigger,
        leftStickX, leftStickY, rightStickX, rightStickY);
}

// Send a high resolution scroll event to the streaming machine
int LiSendHighResScrollEvent(short scrollAmount) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    if (scrollAmount == 0) {
        return 0;
    }

    // Newer version of GFE that use virtual HID devices have a bug that requires
    // the scroll events to be batched to WHEEL_DELTA. Due to the their HID report
    // descriptor, they don't actually support smooth scrolling. _Any_ scroll gets
    // converted into a full WHEEL_DELTA scroll, even if the actual delta is tiny.
    // Similarly, large scrolls are capped at +/- WHEEL_DELTA too so we'll need to
    // split those up too.
    if (needsBatchedScroll) {
        if ((batchedScrollDelta < 0 && scrollAmount > 0) ||
            (batchedScrollDelta > 0 && scrollAmount < 0)) {
            // Reset the accumulated scroll delta when the direction changes
            // FIXME: Maybe reset accumulated delta based on time too?
            batchedScrollDelta = 0;
        }

        batchedScrollDelta += scrollAmount;

        while (abs(batchedScrollDelta) >= LI_WHEEL_DELTA) {
            scrollAmount = batchedScrollDelta > 0 ? LI_WHEEL_DELTA : -LI_WHEEL_DELTA;

            holder = allocatePacketHolder(0);
            if (holder == NULL) {
                return -1;
            }

            holder->channelId = CTRL_CHANNEL_MOUSE;
            holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

            holder->packet.scroll.header.size = BE32(sizeof(NV_SCROLL_PACKET) - sizeof(uint32_t));
            if (AppVersionQuad[0] >= 5) {
                holder->packet.scroll.header.magic = LE32(SCROLL_MAGIC_GEN5);
            }
            else {
                holder->packet.scroll.header.magic = LE32(SCROLL_MAGIC);
            }
            holder->packet.scroll.scrollAmt1 = BE16(scrollAmount);
            holder->packet.scroll.scrollAmt2 = holder->packet.scroll.scrollAmt1;
            holder->packet.scroll.zero3 = 0;

            err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
            if (err != LBQ_SUCCESS) {
                LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
                Limelog("Input queue reached maximum size limit\n");
                freePacketHolder(holder);
                return err;
            }

            batchedScrollDelta -= scrollAmount;
        }

        err = 0;
    }
    else {
        holder = allocatePacketHolder(0);
        if (holder == NULL) {
            return -1;
        }

        holder->channelId = CTRL_CHANNEL_MOUSE;
        holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

        holder->packet.scroll.header.size = BE32(sizeof(NV_SCROLL_PACKET) - sizeof(uint32_t));
        if (AppVersionQuad[0] >= 5) {
            holder->packet.scroll.header.magic = LE32(SCROLL_MAGIC_GEN5);
        }
        else {
            holder->packet.scroll.header.magic = LE32(SCROLL_MAGIC);
        }
        holder->packet.scroll.scrollAmt1 = BE16(scrollAmount);
        holder->packet.scroll.scrollAmt2 = holder->packet.scroll.scrollAmt1;
        holder->packet.scroll.zero3 = 0;

        err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
        if (err != LBQ_SUCCESS) {
            LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
            Limelog("Input queue reached maximum size limit\n");
            freePacketHolder(holder);
        }
    }

    return err;
}

// Send a scroll event to the streaming machine
int LiSendScrollEvent(signed char scrollClicks) {
    return LiSendHighResScrollEvent(scrollClicks * LI_WHEEL_DELTA);
}

// Send a high resolution horizontal scroll event
int LiSendHighResHScrollEvent(short scrollAmount) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // This is a protocol extension only supported with Sunshine
    if (!IS_SUNSHINE()) {
        return LI_ERR_UNSUPPORTED;
    }

    if (scrollAmount == 0) {
        return 0;
    }

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_MOUSE;
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

    holder->packet.hscroll.header.size = BE32(sizeof(SS_HSCROLL_PACKET) - sizeof(uint32_t));
    holder->packet.hscroll.header.magic = LE32(SS_HSCROLL_MAGIC);
    holder->packet.hscroll.scrollAmount = BE16(scrollAmount);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

int LiSendHScrollEvent(signed char scrollClicks) {
    return LiSendHighResHScrollEvent(scrollClicks * LI_WHEEL_DELTA);
}

int LiSendTouchEvent(uint8_t eventType, uint32_t pointerId, float x, float y, float pressureOrDistance,
                     float contactAreaMajor, float contactAreaMinor, uint16_t rotation) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // This is a protocol extension only supported with Sunshine
    if (!(SunshineFeatureFlags & LI_FF_PEN_TOUCH_EVENTS)) {
        return LI_ERR_UNSUPPORTED;
    }

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_TOUCH;

    // Allow move and hover events to be dropped if a newer one arrives, but don't allow
    // state changing events like up/down/leave events to be dropped.
    holder->enetPacketFlags = TOUCH_EVENT_IS_BATCHABLE(eventType) ? 0 : ENET_PACKET_FLAG_RELIABLE;

    holder->packet.touch.header.size = BE32(sizeof(SS_TOUCH_PACKET) - sizeof(uint32_t));
    holder->packet.touch.header.magic = LE32(SS_TOUCH_MAGIC);
    holder->packet.touch.eventType = eventType;
    holder->packet.touch.pointerId = LE32(pointerId);
    holder->packet.touch.rotation = LE16(rotation);
    memset(holder->packet.touch.zero, 0, sizeof(holder->packet.touch.zero));
    floatToNetfloat(x, holder->packet.touch.x);
    floatToNetfloat(y, holder->packet.touch.y);
    floatToNetfloat(pressureOrDistance, holder->packet.touch.pressureOrDistance);
    floatToNetfloat(contactAreaMajor, holder->packet.touch.contactAreaMajor);
    floatToNetfloat(contactAreaMinor, holder->packet.touch.contactAreaMinor);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

int LiSendPenEvent(uint8_t eventType, uint8_t toolType, uint8_t penButtons,
                   float x, float y, float pressureOrDistance,
                   float contactAreaMajor, float contactAreaMinor,
                   uint16_t rotation, uint8_t tilt) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // This is a protocol extension only supported with Sunshine
    if (!(SunshineFeatureFlags & LI_FF_PEN_TOUCH_EVENTS)) {
        return LI_ERR_UNSUPPORTED;
    }

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_PEN;

    // Allow move and hover events to be dropped if a newer one arrives (if no buttons or tool changed),
    // but don't allow state changing events like up/down/leave events to be dropped.
    holder->enetPacketFlags = (TOUCH_EVENT_IS_BATCHABLE(eventType) &&
                               penButtons == currentPenButtonState &&
                               toolType == currentPenToolType) ? 0 : ENET_PACKET_FLAG_RELIABLE;

    holder->packet.pen.header.size = BE32(sizeof(SS_PEN_PACKET) - sizeof(uint32_t));
    holder->packet.pen.header.magic = LE32(SS_PEN_MAGIC);
    holder->packet.pen.eventType = eventType;
    holder->packet.pen.toolType = toolType;
    holder->packet.pen.penButtons = penButtons;
    memset(holder->packet.pen.zero, 0, sizeof(holder->packet.pen.zero));
    floatToNetfloat(x, holder->packet.pen.x);
    floatToNetfloat(y, holder->packet.pen.y);
    floatToNetfloat(pressureOrDistance, holder->packet.pen.pressureOrDistance);
    holder->packet.pen.rotation = LE16(rotation);
    holder->packet.pen.tilt = tilt;
    memset(holder->packet.pen.zero2, 0, sizeof(holder->packet.pen.zero2));
    floatToNetfloat(contactAreaMajor, holder->packet.pen.contactAreaMajor);
    floatToNetfloat(contactAreaMinor, holder->packet.pen.contactAreaMinor);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }
    else {
        // §REVIEW-1118：入佇列失敗時不能先改按鍵狀態，否則下一筆重試會失去 RELIABLE。
        currentPenButtonState = penButtons;
        currentPenToolType = toolType;
    }

    return err;
}

int LiSendControllerArrivalEvent(uint8_t controllerNumber, uint16_t activeGamepadMask, uint8_t type,
                                 uint32_t supportedButtonFlags, uint16_t capabilities) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // Sunshine supports up to 16 controllers
    controllerNumber %= MAX_GAMEPADS;

    // The arrival event is only supported by Sunshine
    if (IS_SUNSHINE()) {
        holder = allocatePacketHolder(0);
        if (holder == NULL) {
            return -1;
        }

        // Send each controller on a separate channel
        holder->channelId = CTRL_CHANNEL_GAMEPAD_BASE + controllerNumber;
        holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

        holder->packet.controllerArrival.header.size = BE32(sizeof(SS_CONTROLLER_ARRIVAL_PACKET) - sizeof(uint32_t));
        holder->packet.controllerArrival.header.magic = LE32(SS_CONTROLLER_ARRIVAL_MAGIC);
        holder->packet.controllerArrival.controllerNumber = controllerNumber;
        holder->packet.controllerArrival.type = type;
        holder->packet.controllerArrival.capabilities = LE16(capabilities);
        holder->packet.controllerArrival.supportedButtonFlags = LE32(supportedButtonFlags);

        err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
        if (err != LBQ_SUCCESS) {
            LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
            Limelog("Input queue reached maximum size limit\n");
            freePacketHolder(holder);
            return err;
        }
    }

    // Send a MC event just in case the host software doesn't support arrival events.
    return LiSendMultiControllerEvent(controllerNumber, activeGamepadMask, 0, 0, 0, 0, 0, 0, 0);
}

int LiSendControllerTouchEvent(uint8_t controllerNumber, uint8_t eventType, uint32_t pointerId, float x, float y, float pressure) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // This is a protocol extension only supported with Sunshine
    if (!(SunshineFeatureFlags & LI_FF_CONTROLLER_TOUCH_EVENTS)) {
        return LI_ERR_UNSUPPORTED;
    }

    // Sunshine supports up to 16 controllers
    controllerNumber %= MAX_GAMEPADS;

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    // Send each controller on a separate channel
    holder->channelId = CTRL_CHANNEL_GAMEPAD_BASE + controllerNumber;

    // Allow move and hover events to be dropped if a newer one arrives, but don't allow
    // state changing events like up/down/leave events to be dropped.
    holder->enetPacketFlags = TOUCH_EVENT_IS_BATCHABLE(eventType) ? 0 : ENET_PACKET_FLAG_RELIABLE;

    holder->packet.controllerTouch.header.size = BE32(sizeof(SS_CONTROLLER_TOUCH_PACKET) - sizeof(uint32_t));
    holder->packet.controllerTouch.header.magic = LE32(SS_CONTROLLER_TOUCH_MAGIC);
    holder->packet.controllerTouch.controllerNumber = controllerNumber;
    holder->packet.controllerTouch.eventType = eventType;
    memset(holder->packet.controllerTouch.zero, 0, sizeof(holder->packet.controllerTouch.zero));
    holder->packet.controllerTouch.pointerId = LE32(pointerId);
    floatToNetfloat(x, holder->packet.controllerTouch.x);
    floatToNetfloat(y, holder->packet.controllerTouch.y);
    floatToNetfloat(pressure, holder->packet.controllerTouch.pressure);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

int LiSendControllerMotionEvent(uint8_t controllerNumber, uint8_t motionType, float x, float y, float z) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // Check for valid motion type values
    // §REVIEW-1119：uint8_t 先提升成 int。motionType 為 0 時 motionType-1 是 -1，
    // -1 >= MAX_MOTION_EVENTS 為假，接著用索引 -1 寫感測狀態。0 與超過上限都要拒絕。
    if (motionType == 0 || motionType > MAX_MOTION_EVENTS) {
        LC_ASSERT(motionType >= 1 && motionType <= MAX_MOTION_EVENTS);
        return -3;
    }

    // This is a protocol extension only supported with Sunshine
    if (!(SunshineFeatureFlags & LI_FF_CONTROLLER_TOUCH_EVENTS)) {
        return LI_ERR_UNSUPPORTED;
    }

    // Sunshine supports up to 16 controllers
    controllerNumber %= MAX_GAMEPADS;

    PltLockMutex(&batchedInputMutex);

    currentGamepadSensorState[controllerNumber][motionType - 1].x = x;
    currentGamepadSensorState[controllerNumber][motionType - 1].y = y;
    currentGamepadSensorState[controllerNumber][motionType - 1].z = z;

    // Queue a packet holder if this is the only pending sensor event
    if (!currentGamepadSensorState[controllerNumber][motionType - 1].dirty) {
        // §REVIEW-1118B：dirty 代表佇列裡已經有 holder。配置在鎖外做，回到鎖內才入佇列，
        // 成功才把 dirty 設成真。若先設成真再入佇列失敗，另一條執行緒會只改數值就回傳成功，
        // 失敗的那條再清掉 dirty，最新的感測值就沒有人送。
        PltUnlockMutex(&batchedInputMutex);

        holder = allocatePacketHolder(0);
        if (holder == NULL) {
            return -1;
        }

        // Send each controller on a separate channel specific to motion sensors
        holder->channelId = CTRL_CHANNEL_SENSOR_BASE + controllerNumber;

        holder->packet.controllerMotion.header.size = BE32(sizeof(SS_CONTROLLER_MOTION_PACKET) - sizeof(uint32_t));
        holder->packet.controllerMotion.header.magic = LE32(SS_CONTROLLER_MOTION_MAGIC);
        holder->packet.controllerMotion.controllerNumber = controllerNumber;
        holder->packet.controllerMotion.motionType = motionType;
        memset(holder->packet.controllerMotion.zero, 0, sizeof(holder->packet.controllerMotion.zero));

        // Remaining fields are set in the input thread based on the latest currentGamepadSensorState values

        PltLockMutex(&batchedInputMutex);
        // 等待配置時另一條執行緒可能已經排進佇列。持鎖檢查，避免排兩份。
        if (!currentGamepadSensorState[controllerNumber][motionType - 1].dirty) {
            err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
            if (err == LBQ_SUCCESS) {
                currentGamepadSensorState[controllerNumber][motionType - 1].dirty = true;
                holder = NULL;
            }
            else {
                LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
                Limelog("Input queue reached maximum size limit\n");
            }
        }
        else {
            err = 0;
        }
        PltUnlockMutex(&batchedInputMutex);

        if (holder != NULL) {
            freePacketHolder(holder);
        }
    }
    else {
        // There's already a packet holder queued to send this event
        PltUnlockMutex(&batchedInputMutex);
        err = 0;
    }

    return err;
}

int LiSendControllerBatteryEvent(uint8_t controllerNumber, uint8_t batteryState, uint8_t batteryPercentage) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    // This is a protocol extension only supported with Sunshine
    if (!IS_SUNSHINE()) {
        return LI_ERR_UNSUPPORTED;
    }

    // Sunshine supports up to 16 controllers
    controllerNumber %= MAX_GAMEPADS;

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    // Send each controller on a separate channel
    holder->channelId = CTRL_CHANNEL_GAMEPAD_BASE + controllerNumber;
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

    holder->packet.controllerBattery.header.size = BE32(sizeof(SS_CONTROLLER_BATTERY_PACKET) - sizeof(uint32_t));
    holder->packet.controllerBattery.header.magic = LE32(SS_CONTROLLER_BATTERY_MAGIC);
    holder->packet.controllerBattery.controllerNumber = controllerNumber;
    holder->packet.controllerBattery.batteryState = batteryState;
    holder->packet.controllerBattery.batteryPercentage = batteryPercentage;
    memset(holder->packet.controllerBattery.zero, 0, sizeof(holder->packet.controllerBattery.zero));

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

// §SC-HID: Send a raw 64-byte Steam Controller input report to the host.
int LiSendScHidInputReport(const uint8_t* data, int dataLen) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    if (!IS_SUNSHINE()) {
        return LI_ERR_UNSUPPORTED;
    }

    // §REVIEW-1119：dataLen 剛好 64 但 data 是 NULL 時，下面的 memcpy 會對空指標讀 64 bytes。
    if (data == NULL || dataLen != SS_SC_HID_REPORT_MAX) {
        return -3;
    }

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_GAMEPAD_BASE;
    holder->enetPacketFlags = ENET_PACKET_FLAG_UNSEQUENCED;

    holder->packet.scHidInput.header.size = BE32(sizeof(SS_SC_HID_INPUT_PACKET) - sizeof(uint32_t));
    holder->packet.scHidInput.header.magic = LE32(SS_SC_HID_INPUT_MAGIC);
    memcpy(holder->packet.scHidInput.data, data, SS_SC_HID_REPORT_MAX);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}

// §SC-HID Phase 2C: Send the real SC's feature RESPONSE back to the host
// (0x55000008) so the host's virtual device can answer Steam's GET_FEATURE.
// seq echoes the request; reportId is the HID report id; data is 64 bytes.
int LiSendScHidFeatureReport(uint8_t seq, uint8_t reportId, const uint8_t* data, int dataLen) {
    PPACKET_HOLDER holder;
    int err;

    if (!initialized) {
        return -2;
    }

    if (!IS_SUNSHINE()) {
        return LI_ERR_UNSUPPORTED;
    }

    // §REVIEW-1119：dataLen 剛好 64 但 data 是 NULL 時，下面的 memcpy 會對空指標讀 64 bytes。
    if (data == NULL || dataLen != SS_SC_HID_REPORT_MAX) {
        return -3;
    }

    holder = allocatePacketHolder(0);
    if (holder == NULL) {
        return -1;
    }

    holder->channelId = CTRL_CHANNEL_GAMEPAD_BASE;
    // §REVIEW-1118B：GET_FEATURE 回應是低頻握手，掉一包 Steam 會把手把踢掉。
    // 可靠傳送的頭部阻塞只擋同一 ENet 通道上排在後面的可靠封包。手把 0 的狀態本來就是
    // 可靠的，其他通道與不排序的 input report 不受影響。接收端只看封包內容。
    holder->enetPacketFlags = ENET_PACKET_FLAG_RELIABLE;

    holder->packet.scHidFeature.header.size = BE32(sizeof(SS_SC_HID_FEATURE_PACKET) - sizeof(uint32_t));
    holder->packet.scHidFeature.header.magic = LE32(SS_SC_HID_FEATURE_MAGIC);
    holder->packet.scHidFeature.seq = seq;
    holder->packet.scHidFeature.reportId = reportId;
    holder->packet.scHidFeature.zero[0] = 0;
    holder->packet.scHidFeature.zero[1] = 0;
    memcpy(holder->packet.scHidFeature.data, data, SS_SC_HID_REPORT_MAX);

    err = LbqOfferQueueItem(&packetQueue, holder, &holder->entry);
    if (err != LBQ_SUCCESS) {
        LC_ASSERT(err == LBQ_BOUND_EXCEEDED);
        Limelog("Input queue reached maximum size limit\n");
        freePacketHolder(holder);
    }

    return err;
}
