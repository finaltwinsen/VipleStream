#include "Limelight-internal.h"
#include "AudioGapLog.h"

#if defined(LC_DEBUG) && !defined(LC_FUZZING)
// This enables FEC validation mode with a synthetic drop
// and recovered packet checks vs the original input. It
// is on by default for debug builds.
//
// NB: Unlike the video FEC feature of the same name, this
// is much more restrictive in terms of when the validation
// runs. Due to the logic to immediately return in-order
// data packets, it requires non-consecutive data packets to
// trigger the call to completeFecBlock(). Missing or OOO
// packets will do the job.
#define FEC_VALIDATION_MODE
#define FEC_VERBOSE
#endif

#define RTP_PAYLOAD_TYPE_AUDIO   97
#define RTP_PAYLOAD_TYPE_FEC     127

// §AUD-PLC-GAP 2026-08-07：整塊 FEC block 全滅（burst 丟包常態路徑）快轉
// 跳過時，要補發給上層的 size=0 placeholder 數。上層 AudioStream 對 size==0
// 逐個呼叫 decodeAndPlaySample(NULL,0) 觸發 Opus PLC，避免時間軸直接縮短。
// clamp 理由：事故型大 gap（數十~數千包）若等量補發只會灌爆播放佇列、堆高
// 延遲，且 Opus PLC 連續外插超過 ~100ms 後輸出趨近靜音，補多無益。
// 佇列在 AudioStream.c 只有單一靜態實例，故用檔案層級狀態即可。
#define RTPA_MAX_PLC_PLACEHOLDERS 5
static uint32_t pendingPlcPlaceholders;

// §AUDIO-GAP：FEC 還原之前的音訊資料包序號缺口統計。只在音訊接收執行緒與收尾時碰，
// 佇列只有單一靜態實例，故用檔案層級狀態；計數邏輯在 AudioGapLog.h。
static AUDIO_GAP_STATE audioGapState;

// §AUDIO-FEC-DELAY：host 協商成功後把同位包延到下一組的資料包之後才送；等待規則需要這面旗標，
// 但 RtpAudioQueue.h 的結構要與 Sunshine 副本一致，所以放檔內 static。初始化時重設，
// RtspConnection.c 收到 ANNOUNCE 回應標頭才設 true（只有收到主機確認才改等待規則）。
static bool audioFecDelayNegotiated;

void RtpaSetAudioFecDelayNegotiated(bool negotiated) {
    audioFecDelayNegotiated = negotiated;
}

// 最後一個同位包延後的量（微秒）：5 ms 封包跟在下一組第 2 包後面＝10 ms；10 ms 封包跟在下一組第 1 包後面＝10 ms。
// 與 Sunshine/src/audio_fec_delay.h 同一條規則（client 端只有 common-c，不 include 那份）。
static uint64_t audioFecDelayUs(void) {
    const unsigned packetMs = AudioPacketDuration > 0 ? (unsigned)AudioPacketDuration : 5u;
    const unsigned packets = packetMs < 10u ? 2u : 1u;
    return (uint64_t)packetMs * packets * 1000u;
}

// 上一組的同位包應該都已經過了：下一組裡，比「最後一個同位包跟著的那一包」更後面的資料包已經到（或再下一組都來了）。
// 沒看過亂序時封包照順序到，這時還缺就是真的掉了，不必等滿時間上限——多等只會讓後面已經收到的聲音更晚交出去。
static bool audioFecDelayParityPassed(PRTP_AUDIO_QUEUE queue) {
    const int lastFollowed = AudioPacketDuration >= 10 ? 0 : RTPA_FEC_SHARDS - 1;
    const RTPA_FEC_BLOCK* nextBlock = queue->blockHead->next;

    if (nextBlock == NULL) {
        return false;
    }
    if (nextBlock->next != NULL ||
            nextBlock->fecHeader.baseSequenceNumber != (uint16_t)(queue->blockHead->fecHeader.baseSequenceNumber + RTPA_DATA_SHARDS)) {
        return true;
    }
    for (int i = lastFollowed + 1; i < RTPA_DATA_SHARDS; i++) {
        if (nextBlock->marks[i] == 0) {
            return true;
        }
    }
    return false;
}

static unsigned audioGapPacketMs(void) {
    return AudioPacketDuration > 0 ? (unsigned)AudioPacketDuration : 5u;
}

// §AUDIO-GAP：給 AudioStream.c 標示這場是否走多連線去重；宣告不進會和 Sunshine 同步的 RtpAudioQueue.h。
void RtpaSetAudioGapMultiLink(bool multiLink) {
    audioGapSetMultiLink(&audioGapState, multiLink);
}

// §AUDIO-GAP：收尾或滿 60 秒時整理這一窗的缺口成一行（沒有掉包回 0），然後清空這窗統計。
int RtpaFlushAudioGaps(char* line, size_t size, bool final) {
    int n;

    audioGapFlush(&audioGapState, audioGapPacketMs());
    n = audioGapFormatLine(&audioGapState, line, size, final);
    audioGapResetWindow(&audioGapState);
    return n;
}

// §M01-A：上游在這個檔案用 LC_ASSERT_VT 檢查 host 送來的資料（shard 長度、
// FEC header、timestamp、FEC 重建結果）。LC_ASSERT_VT 在 debug 建置等於
// assert，封包毀損或長度錯誤就 abort（2026-09-23 20:06:43 Pixel 5 AudioRecv
// 在 block size 檢查 SIGABRT）；release 建置則完全不檢查。§F1-DBG-ASSERT
// 只處理了視訊幀號路徑，這裡把音訊佇列裡對網路輸入的 LC_ASSERT_VT 改成
// runtime 處理，行為與 release 一致（拒收／停用 FEC／照常繼續），只多一筆
// 節流 log。純內部不變式（串列結構、計數）仍保留 LC_ASSERT。
// 回傳 true 表示這次可以印（每個呼叫點每秒最多一筆）。
static bool rtpaViolationLogAllowed(uint64_t* lastLogMs) {
    uint64_t nowMs = PltGetMillis();
    if (*lastLogMs == 0 || nowMs - *lastLogMs >= 1000) {
        *lastLogMs = nowMs;
        return true;
    }
    return false;
}

void RtpaInitializeQueue(PRTP_AUDIO_QUEUE queue) {
    memset(queue, 0, sizeof(*queue));

    pendingPlcPlaceholders = 0; // §AUD-PLC-GAP
    audioGapInit(&audioGapState); // §AUDIO-GAP
    audioFecDelayNegotiated = false; // §AUDIO-FEC-DELAY：新的一場還沒協商

    // We will start in the synchronizing state, where we wait for the first
    // full FEC block before reporting losses, out of order packets, etc.
    queue->synchronizing = true;

    // Older versions of GFE violate some invariants that our FEC code requires, so we turn it off for
    // anything older than GFE 3.19 just to be safe. GFE seems to have changed to the "modern" behavior
    // between GFE 3.18 and 3.19.
    //
    // In the case of GFE 3.13, it does send FEC packets but it requires very special handling because:
    // a) data and FEC shards may vary in size
    // b) FEC blocks can start on boundaries that are not multiples of RTPA_DATA_SHARDS
    //
    // It doesn't seem worth it to sink a bunch of hours into figure out how to properly handle audio FEC
    // for a 3 year old version of GFE that almost nobody uses. Instead, we'll just disable the FEC queue
    // entirely and pass all audio data straight to the decoder.
    //
    if (!APP_VERSION_AT_LEAST(7, 1, 415)) {
        Limelog("Audio FEC has been disabled due to an incompatibility with your host's old software.\n");
        Limelog("Audio quality may suffer on unreliable network connections due to lack of FEC!\n");
        queue->incompatibleServer = true;
    }

    reed_solomon_init();

    // The number of data and parity shards is constant, so we can reuse
    // the same RS matrices for all traffic.
    queue->rs = reed_solomon_new(RTPA_DATA_SHARDS, RTPA_FEC_SHARDS);
    if (queue->rs == NULL) {
        Limelog("Failed to allocate Reed-Solomon codec for audio FEC; disabling FEC\n");
        queue->incompatibleServer = true;
    }
    else {

    // For unknown reasons, the RS parity matrix computed by our RS implementation
    // doesn't match the one Nvidia uses for audio data. I'm not exactly sure why,
    // but we can simply replace it with the matrix generated by OpenFEC which
    // works correctly. This is possible because the data and FEC shard count is
    // constant and known in advance.
    const unsigned char parity[] = { 0x77, 0x40, 0x38, 0x0e, 0xc7, 0xa7, 0x0d, 0x6c };
    memcpy(queue->rs->p, parity, sizeof(parity));
    }
}

static void validateFecBlockState(PRTP_AUDIO_QUEUE queue) {
#ifdef LC_DEBUG
    PRTPA_FEC_BLOCK lastBlock = queue->blockHead;

    // The next sequence number must not be less than the oldest BSN unless we're still synchronizing with the source
    LC_ASSERT(!isBefore16(queue->nextRtpSequenceNumber, queue->oldestRtpBaseSequenceNumber) || queue->synchronizing);

    if (lastBlock == NULL) {
        return;
    }

    uint16_t lastSeqNum = lastBlock->fecHeader.baseSequenceNumber;
    uint32_t lastTs = lastBlock->fecHeader.baseTimestamp;

    // The head should not have a previous entry
    LC_ASSERT(lastBlock->prev == NULL);

    // The next sequence number must not exceed the first FEC block (otherwise it should have been dequeued and freed)
    LC_ASSERT(isBefore16(queue->nextRtpSequenceNumber, queue->blockHead->fecHeader.baseSequenceNumber + RTPA_DATA_SHARDS));

    // The first FEC block should not be before the oldest BSN (or we will drop packets that belong in that FEC block).
    LC_ASSERT(!isBefore16(queue->blockHead->fecHeader.baseSequenceNumber, queue->oldestRtpBaseSequenceNumber));

    PRTPA_FEC_BLOCK block = lastBlock->next;
    while (block != NULL) {
        // Ensure the list is sorted correctly
        LC_ASSERT(isBefore16(lastSeqNum, block->fecHeader.baseSequenceNumber));

        // Ensure entry invariants are satisfied
        //
        // §M01-A：timestamp／shard 長度／payload type／ssrc 都來自 host，上游
        // 用 LC_ASSERT_VT。新 block 用第一個到達封包的長度建立，不和既有
        // block 比對，所以一個長度錯誤的封包開出新 block 就會讓這裡在 debug
        // 版 abort（release 版不檢查，要等同一 block 下一包長度不符才停用
        // FEC）。改成節流 log，行為與 release 一致。
        if (!isBefore32(lastTs, block->fecHeader.baseTimestamp) ||
            block->blockSize != lastBlock->blockSize ||
            block->fecHeader.payloadType != lastBlock->fecHeader.payloadType ||
            block->fecHeader.ssrc != lastBlock->fecHeader.ssrc) {
            static uint64_t lastListMismatchLogMs;
            if (rtpaViolationLogAllowed(&lastListMismatchLogMs)) {
                Limelog("[VIPLE-AUDIO] §M01-A FEC block %u (ts=%u size=%u pt=%u ssrc=%u) inconsistent with block %u (ts=%u size=%u pt=%u ssrc=%u)\n",
                        block->fecHeader.baseSequenceNumber, block->fecHeader.baseTimestamp,
                        block->blockSize, block->fecHeader.payloadType, block->fecHeader.ssrc,
                        lastBlock->fecHeader.baseSequenceNumber, lastBlock->fecHeader.baseTimestamp,
                        lastBlock->blockSize, lastBlock->fecHeader.payloadType, lastBlock->fecHeader.ssrc);
            }
        }

        // Ensure the list itself is consistent
        LC_ASSERT(block->prev == lastBlock);
        LC_ASSERT(block->next != NULL || queue->blockTail == block);

        lastBlock = block;
        block = block->next;
    }
#endif
}

static PRTPA_FEC_BLOCK allocateFecBlock(PRTP_AUDIO_QUEUE queue, uint16_t blockSize) {
    PRTPA_FEC_BLOCK block = queue->freeBlockHead;

    if (block != NULL) {
        LC_ASSERT(queue->freeBlockCount > 0);

        // If the block size matches, we're good to go
        if (block->blockSize == blockSize) {
            // Advance the free block list to the next entry
            queue->freeBlockHead = block->next;
            queue->freeBlockCount--;

            // Return the new block
            return block;
        }
        else {
            // The block size didn't match. This should never happen with GFE
            // because it uses constant sized data shards, but Sunshine can
            // trigger this condition. If it does happen, let's free the cached
            // entry so we can populate the cache with correctly sized blocks.
            queue->freeBlockHead = block->next;
            queue->freeBlockCount--;

            // Free the existing block
            free(block);
        }
    }
    else {
        LC_ASSERT(queue->freeBlockCount == 0);
    }

    // We either didn't have any free entries or the block
    // size didn't match, so allocate a new FEC block now.
    size_t dataPacketSize = (size_t)blockSize + sizeof(RTP_PACKET);
    return malloc(sizeof(*block) + (RTPA_DATA_SHARDS * dataPacketSize) + (RTPA_FEC_SHARDS * (size_t)blockSize));
}

static void freeFecBlockHead(PRTP_AUDIO_QUEUE queue) {
    PRTPA_FEC_BLOCK blockHead = queue->blockHead;

    queue->blockHead = queue->blockHead->next;
    if (queue->blockHead != NULL) {
        queue->blockHead->prev = NULL;
    }
    else {
        LC_ASSERT(queue->blockTail == blockHead);
        queue->blockTail = NULL;
    }

    queue->oldestRtpBaseSequenceNumber = blockHead->fecHeader.baseSequenceNumber + RTPA_DATA_SHARDS;

    // Once we complete an FEC block (successfully or not), we're synchronized with the source
    queue->synchronizing = false;

    validateFecBlockState(queue);

    if (queue->freeBlockCount >= RTPA_CACHED_FEC_BLOCK_LIMIT) {
        // Too many entries cached, so just free this one
        free(blockHead);
    }
    else {
        // Place this entry at the head of the free list for better cache behavior
        blockHead->next = queue->freeBlockHead;
        queue->freeBlockHead = blockHead;
        queue->freeBlockCount++;
    }
}

void RtpaCleanupQueue(PRTP_AUDIO_QUEUE queue) {
    pendingPlcPlaceholders = 0; // §AUD-PLC-GAP
    audioGapInit(&audioGapState); // §AUDIO-GAP
    audioFecDelayNegotiated = false; // §AUDIO-FEC-DELAY

    while (queue->blockHead != NULL) {
        PRTPA_FEC_BLOCK block = queue->blockHead;
        queue->blockHead = block->next;
        free(block);
    }

    queue->blockTail = NULL;

    while (queue->freeBlockHead != NULL) {
        PRTPA_FEC_BLOCK block = queue->freeBlockHead;
        queue->freeBlockHead = block->next;
        queue->freeBlockCount--;
        free(block);
    }

    LC_ASSERT(queue->freeBlockCount == 0);

    if (queue->rs != NULL) {
        reed_solomon_release(queue->rs);
    }
    queue->rs = NULL;
}

static PRTPA_FEC_BLOCK getFecBlockForRtpPacket(PRTP_AUDIO_QUEUE queue, PRTP_PACKET packet, uint16_t length) {
    uint32_t fecBlockSsrc;
    uint16_t fecBlockBaseSeqNum;
    uint32_t fecBlockBaseTs;
    uint16_t blockSize;
    uint8_t fecBlockPayloadType;

    validateFecBlockState(queue);

    if (packet->packetType == RTP_PAYLOAD_TYPE_AUDIO) {
        if (length < sizeof(RTP_PACKET)) {
            // §M01-A：網路輸入，runtime 已拒收；拿掉 debug 版的 LC_ASSERT_VT
            queue->stats.packetCountInvalid++;
            Limelog("RTP audio data packet too small: %u\n", length);
            return NULL;
        }

        queue->stats.packetCountAudio++;

        // Remember if we've received out-of-sequence packets lately. We can use
        // this knowledge to more quickly give up on FEC blocks.
        if (!queue->synchronizing && isBefore16(packet->sequenceNumber, queue->oldestRtpBaseSequenceNumber)) {
            queue->lastOosSequenceNumber = packet->sequenceNumber;
            queue->stats.packetCountOOS++;
            if (!queue->receivedOosData) {
                Limelog("Leaving fast audio recovery mode after OOS audio data (%u < %u)\n",
                        packet->sequenceNumber, queue->oldestRtpBaseSequenceNumber);
                queue->receivedOosData = true;
            }
        }
        // This condition looks odd, but it's just a simple way to check if we've gone
        // more than 32767 packets without an OOS packet.
        else if (queue->receivedOosData && isBefore16(queue->oldestRtpBaseSequenceNumber, queue->lastOosSequenceNumber)) {
            Limelog("Entering fast audio recovery mode after sequenced audio data\n");
            queue->receivedOosData = false;
        }

        // This is a data packet, so we will need to synthesize an FEC header
        fecBlockPayloadType = packet->packetType;
        fecBlockBaseSeqNum = (packet->sequenceNumber / RTPA_DATA_SHARDS) * RTPA_DATA_SHARDS;
        fecBlockBaseTs = packet->timestamp - ((packet->sequenceNumber - fecBlockBaseSeqNum) * AudioPacketDuration);
        fecBlockSsrc = packet->ssrc;

        blockSize = length - sizeof(RTP_PACKET);
    }
    else if (packet->packetType == RTP_PAYLOAD_TYPE_FEC) {
        PAUDIO_FEC_HEADER fecHeader = (PAUDIO_FEC_HEADER)(packet + 1);

        if (length < sizeof(RTP_PACKET) + sizeof(AUDIO_FEC_HEADER)) {
            // §M01-A：網路輸入，runtime 已拒收；拿掉 debug 版的 LC_ASSERT_VT
            queue->stats.packetCountFecInvalid++;
            Limelog("RTP audio FEC packet too small: %u\n", length);
            return NULL;
        }

        queue->stats.packetCountFec++;

        // This is an FEC packet, so we can just copy (and byteswap) the FEC header
        fecBlockPayloadType = fecHeader->payloadType;
        fecBlockBaseSeqNum = BE16(fecHeader->baseSequenceNumber);
        fecBlockBaseTs = BE32(fecHeader->baseTimestamp);
        fecBlockSsrc = BE32(fecHeader->ssrc);

        // Ensure the FEC shard index is valid to prevent OOB access
        // later during recovery.
        if (fecHeader->fecShardIndex >= RTPA_FEC_SHARDS) {
            // §M01-A：網路輸入，runtime 已拒收；拿掉 debug 版的 LC_ASSERT_VT
            queue->stats.packetCountFecInvalid++;
            Limelog("Too many audio FEC shards: %u\n", fecHeader->fecShardIndex);
            return NULL;
        }

        if (fecBlockBaseSeqNum % RTPA_DATA_SHARDS != 0) {
            // The FEC blocks must start on a RTPA_DATA_SHARDS boundary for our queuing logic to work. This isn't
            // the case for older versions of GeForce Experience (at least 3.13). Disable the FEC logic if this
            // invariant is validated.
            queue->stats.packetCountFecInvalid++;
            Limelog("Invalid FEC block base sequence number (got %u, expected %u)\n",
                    fecBlockBaseSeqNum, (fecBlockBaseSeqNum / RTPA_DATA_SHARDS) * RTPA_DATA_SHARDS);
            Limelog("Audio FEC has been disabled due to an incompatibility with your host's old software!\n");
            // §M01-A：網路輸入；release 行為（停用音訊 FEC）本身就是防衛，
            // 拿掉上游的 LC_ASSERT_VT(fecBlockBaseSeqNum % RTPA_DATA_SHARDS == 0)
            queue->incompatibleServer = true;
            return NULL;
        }

        blockSize = length - sizeof(RTP_PACKET) - sizeof(AUDIO_FEC_HEADER);
    }
    else {
        // §M01-A：網路輸入，runtime 已拒收；拿掉 debug 版的 LC_ASSERT_VT
        Limelog("Invalid RTP audio payload type: %u\n", packet->packetType);
        return NULL;
    }

    // §M01-A 縱深防衛：音訊有加密時是 AES-CBC＋PKCS7，密文長度一定是 16 的
    // 倍數，data shard（len-12）與 FEC shard（len-24）的 blockSize 都是。
    // 不是 16 的倍數就一定是 client 端毀損（例如 QUIC ring 讀到殘留 len），
    // 不可能是 host 合法送出的封包：只丟這一包（同一 block 的 FEC 仍可把它
    // 重建回來），不要讓它走到下面的 block size 比對而停用整場音訊 FEC。
    // 合法的變長 host（GFE 3.13、舊版 Sunshine）加密後長度仍是 16 的倍數，
    // 下面的舊 host 判斷不受影響；未加密的音訊不檢查；wire 不變。
    if (AudioEncryptionEnabled && (blockSize % 16) != 0) {
        static uint64_t lastCorruptLengthLogMs;
        queue->stats.packetCountFecInvalid++;
        if (rtpaViolationLogAllowed(&lastCorruptLengthLogMs)) {
            Limelog("[VIPLE-AUDIO] §M01-A corrupt audio shard length (seq=%u pt=%u len=%u) — dropped, FEC kept\n",
                    packet->sequenceNumber, packet->packetType, length);
        }
        return NULL;
    }

    // §AUDIO-GAP：FEC 還原之前的序號檢查點。音訊資料包先記原始序號（重複包由 AudioGapLog 的
    // 重排窗去重，晚到的亂序包可以補回缺口）；同位包與已停用 FEC 的舊 host 不記。
    if (packet->packetType == RTP_PAYLOAD_TYPE_AUDIO) {
        audioGapOnPacket(&audioGapState, packet->sequenceNumber, audioGapPacketMs());
    }

    // Synchronize the nextRtpSequenceNumber and oldestRtpBaseSequenceNumber values
    // when the connection begins. Start on the next FEC block boundary, so we can
    // be sure we aren't starting in the middle (which will lead to a spurious audio
    // data block recovery warning on connection start if we miss more than 2 packets).
    if (queue->synchronizing && queue->oldestRtpBaseSequenceNumber == 0) {
        queue->nextRtpSequenceNumber = queue->oldestRtpBaseSequenceNumber = fecBlockBaseSeqNum + RTPA_DATA_SHARDS;
        return NULL;
    }

    // Drop packets from FEC blocks that have already been completed
    if (isBefore16(fecBlockBaseSeqNum, queue->oldestRtpBaseSequenceNumber)) {
        return NULL;
    }

    // Look for an existing FEC block
    PRTPA_FEC_BLOCK existingBlock = queue->blockHead;
    while (existingBlock != NULL) {
        if (existingBlock->fecHeader.baseSequenceNumber == fecBlockBaseSeqNum) {
            // The FEC header data should match for all packets
            //
            // §M01-A：這三項都來自 host（FEC header 或 data 封包的 RTP 標頭）。
            // 上游用 LC_ASSERT_VT，debug 版遇到不一致就 abort；release 版不
            // 檢查、照常收下（以最先到的封包建立的 header 為準）。改成節流
            // log 後繼續，行為與 release 一致。
            if (existingBlock->fecHeader.payloadType != fecBlockPayloadType ||
                existingBlock->fecHeader.baseTimestamp != fecBlockBaseTs ||
                existingBlock->fecHeader.ssrc != fecBlockSsrc) {
                static uint64_t lastHeaderMismatchLogMs;
                if (rtpaViolationLogAllowed(&lastHeaderMismatchLogMs)) {
                    Limelog("[VIPLE-AUDIO] §M01-A FEC header mismatch in block %u (seq=%u pt=%u len=%u): pt %u/%u ts %u/%u ssrc %u/%u\n",
                            fecBlockBaseSeqNum, packet->sequenceNumber, packet->packetType, length,
                            existingBlock->fecHeader.payloadType, fecBlockPayloadType,
                            existingBlock->fecHeader.baseTimestamp, fecBlockBaseTs,
                            existingBlock->fecHeader.ssrc, fecBlockSsrc);
                }
            }

            // The block size must match in order to safely copy shards into it
            if (existingBlock->blockSize != blockSize) {
                // This can happen with older versions of GeForce Experience (3.13) and Sunshine that don't use a
                // constant size for audio packets.
                queue->stats.packetCountFecInvalid++;
                Limelog("Audio block size mismatch (got %u, expected %u)\n", blockSize, existingBlock->blockSize);
                // §M01-A：附上 seq／payload type／原始長度／加密狀態，分辨「host
                // 真的送了變長封包」與「client 端長度毀損」。判讀：enc=1 且
                // blockSize%16≠0 ⇒ client 端毀損（上面的縱深防衛已先擋掉，照理
                // 不會走到這裡）；enc=1 且 blockSize%16==0 ⇒ host 真的送了變長
                // 封包。2026-09-23 20:06:43 的實例是 pt=97、標頭正確、len=360
                // （恰為 FEC 封包長度 12+12+336）→ QUIC ring 讀到上一輪殘留的
                // len（AudioStream.c 已同步修正）。
                Limelog("[VIPLE-AUDIO] §M01-A block size mismatch detail: seq=%u pt=%u len=%u blockSize=%u enc=%d block=%u (had data=%u fec=%u)\n",
                        packet->sequenceNumber, packet->packetType, length, blockSize,
                        AudioEncryptionEnabled ? 1 : 0, fecBlockBaseSeqNum,
                        existingBlock->dataShardsReceived, existingBlock->fecShardsReceived);
                Limelog("Audio FEC has been disabled due to an incompatibility with your host's old software!\n");
                // §M01-A：上游在此還有 LC_ASSERT_VT(existingBlock->blockSize == blockSize)，
                // 等於對網路輸入做 assert，debug 版 SIGABRT。release 版的處理
                // （拒收這包並停用音訊 FEC）就是上游對真正變長 host 的正確防衛，照做。
                queue->incompatibleServer = true;
                return NULL;
            }

            // If the block is completed, don't return it
            return existingBlock->fullyReassembled ? NULL : existingBlock;
        }
        else if (isBefore16(fecBlockBaseSeqNum, existingBlock->fecHeader.baseSequenceNumber)) {
            // The new block goes right before this one
            break;
        }

        existingBlock = existingBlock->next;
    }

    // We didn't find an existing FEC block, so we'll have to allocate one
    size_t dataPacketSize = (size_t)blockSize + sizeof(RTP_PACKET);
    PRTPA_FEC_BLOCK block = allocateFecBlock(queue, blockSize);
    if (block == NULL) {
        return NULL;
    }

    memset(block, 0, sizeof(*block));

    block->queueTimeUs = PltGetMicroseconds();
    block->blockSize = blockSize;
    memset(block->marks, 1, sizeof(block->marks));

    // Set up the FEC header
    block->fecHeader.payloadType = fecBlockPayloadType;
    block->fecHeader.baseSequenceNumber = fecBlockBaseSeqNum;
    block->fecHeader.baseTimestamp = fecBlockBaseTs;
    block->fecHeader.ssrc = fecBlockSsrc;

    // Set up packet buffers pointing into the slab we allocated
    uint8_t* data = (uint8_t*)(block + 1);
    for (int i = 0; i < RTPA_DATA_SHARDS; i++) {
        block->dataPackets[i] = (PRTP_PACKET)data;
        data += dataPacketSize;
    }
    for (int i = 0; i < RTPA_FEC_SHARDS; i++) {
        block->fecPackets[i] = data;
        data += blockSize;
    }

    // Place this block into the list in order
    if (existingBlock != NULL) {
        // This new block comes right before existingBlock
        PRTPA_FEC_BLOCK prevBlock = existingBlock->prev;

        existingBlock->prev = block;

        if (prevBlock == NULL) {
            LC_ASSERT(queue->blockHead == existingBlock);
            queue->blockHead = block;
        }
        else {
            prevBlock->next = block;
        }

        block->prev = prevBlock;
        block->next = existingBlock;
    }
    else {
        // This block goes at the tail of the list
        block->prev = queue->blockTail;
        if (queue->blockTail != NULL) {
            queue->blockTail->next = block;
        }
        queue->blockTail = block;
        if (queue->blockHead == NULL) {
            queue->blockHead = block;
        }
    }

    validateFecBlockState(queue);

    return block;
}

static bool completeFecBlock(PRTP_AUDIO_QUEUE queue, PRTPA_FEC_BLOCK block) {
    uint8_t* shards[RTPA_TOTAL_SHARDS];

    // If we don't have enough shards, we can't do anything.
    // FEC validation mode requires one additional shard.
#ifdef FEC_VALIDATION_MODE
    if (block->dataShardsReceived + block->fecShardsReceived < RTPA_DATA_SHARDS + 1) {
#else
    if (block->dataShardsReceived + block->fecShardsReceived < RTPA_DATA_SHARDS) {
#endif
        return false;
    }

    // If we have all data shards, don't bother with any recovery
    // unless we're in FEC validation mode
    LC_ASSERT(block->dataShardsReceived <= RTPA_DATA_SHARDS);
#ifndef FEC_VALIDATION_MODE
    if (block->dataShardsReceived == RTPA_DATA_SHARDS) {
        return true;
    }
#endif

    // We have recovery to do. Let's build the array.
    for (int i = 0; i < RTPA_DATA_SHARDS; i++) {
        shards[i] = (uint8_t*)(block->dataPackets[i] + 1);
    }
    for (int i = 0; i < RTPA_FEC_SHARDS; i++) {
        shards[RTPA_DATA_SHARDS + i] = block->fecPackets[i];
    }

#ifdef FEC_VALIDATION_MODE
    unsigned int dropIndex;

    // Choose a successfully received packet to drop
    do {
        dropIndex = rand() % RTPA_DATA_SHARDS;
    } while (block->marks[dropIndex]);

    // Copy the original data to validate later
    PRTP_PACKET droppedRtpPacket = malloc(sizeof(RTP_PACKET) + block->blockSize);
    memcpy(droppedRtpPacket, block->dataPackets[dropIndex], sizeof(RTP_PACKET) + block->blockSize);

    // Fake the drop by setting the mark bit and zeroing the "missing" packet
    block->marks[dropIndex] = 1;
    memset(block->dataPackets[dropIndex], 0, sizeof(RTP_PACKET) + block->blockSize);
#endif

    int res = reed_solomon_decode(queue->rs, shards, block->marks, RTPA_TOTAL_SHARDS, block->blockSize);
    if (res != 0) {
        // We should always have enough data to recover the entire block since we checked above.
        LC_ASSERT(res == 0);
        return false;
    }

    // We will need to recover the RTP packet using the FEC header
    for (int i = 0; i < RTPA_DATA_SHARDS; i++) {
        if (block->marks[i]) {
            block->dataPackets[i]->header = 0x80; // RTPv2
            block->dataPackets[i]->packetType = block->fecHeader.payloadType;
            block->dataPackets[i]->sequenceNumber = block->fecHeader.baseSequenceNumber + i;
            block->dataPackets[i]->timestamp = block->fecHeader.baseTimestamp + (i * AudioPacketDuration);
            block->dataPackets[i]->ssrc = block->fecHeader.ssrc;

            block->marks[i] = 0;
        }
    }


    if (block->dataShardsReceived != RTPA_DATA_SHARDS) {
        const uint32_t recovered = RTPA_DATA_SHARDS - block->dataShardsReceived;

        queue->stats.packetCountFecRecovered += recovered;
        audioGapOnRecovered(&audioGapState, recovered); // §AUDIO-GAP
#ifdef FEC_VERBOSE
        Limelog("Recovered %d audio data shards from block %d\n",
                RTPA_DATA_SHARDS - block->dataShardsReceived,
                block->fecHeader.baseSequenceNumber);
#endif
    }

#ifdef FEC_VALIDATION_MODE
    // Check the RTP header values
    //
    // §M01-A：驗證模式（只在 debug）比對「合成丟包後重建」與實收封包。重建
    // 不一致代表 host 的 FEC header／parity 與 data shard 對不上，或實收封包
    // 本身已毀損——都是網路輸入。上游用 LC_ASSERT_VT 直接 abort，且逐 byte
    // 印 log。改成節流 log，並把實收封包還原回 block：release 版沒有合成
    // 丟包，交付的本來就是實收封包，debug／release 交付內容因此一致。
    // 代價：我們自己重建程式的錯誤只剩這行 log 看得到（測試時 grep 它）。
    bool validationFailed =
        block->dataPackets[dropIndex]->header != droppedRtpPacket->header ||
        block->dataPackets[dropIndex]->packetType != droppedRtpPacket->packetType ||
        block->dataPackets[dropIndex]->sequenceNumber != droppedRtpPacket->sequenceNumber ||
        block->dataPackets[dropIndex]->timestamp != droppedRtpPacket->timestamp ||
        block->dataPackets[dropIndex]->ssrc != droppedRtpPacket->ssrc;
    int recoveryErrors = 0;
    int firstErrorOffset = -1;

    // Check the data itself - use memcmp() and only loop if an error is detected
    if (memcmp(block->dataPackets[dropIndex] + 1, droppedRtpPacket + 1, block->blockSize)) {
        unsigned char* actualData = (unsigned char*)(block->dataPackets[dropIndex] + 1);
        unsigned char* expectedData = (unsigned char*)(droppedRtpPacket + 1);

        for (int j = 0; j < block->blockSize; j++) {
            if (actualData[j] != expectedData[j]) {
                if (firstErrorOffset < 0) {
                    firstErrorOffset = j;
                }
                recoveryErrors++;
            }
        }

        validationFailed = true;
    }

    if (validationFailed) {
        static uint64_t lastValidationLogMs;
        static uint32_t validationFailures;

        validationFailures++;
        if (rtpaViolationLogAllowed(&lastValidationLogMs)) {
            Limelog("[VIPLE-AUDIO] §M01-A FEC validation mismatch: block %u shard %u, %d byte errors (first at %d), total failures %u — keeping received packet\n",
                    block->fecHeader.baseSequenceNumber, dropIndex, recoveryErrors,
                    firstErrorOffset, validationFailures);
        }

        memcpy(block->dataPackets[dropIndex], droppedRtpPacket, sizeof(RTP_PACKET) + block->blockSize);
    }

    free(droppedRtpPacket);
#endif

    return true;
}

static bool queueHasPacketReady(PRTP_AUDIO_QUEUE queue) {
    validateFecBlockState(queue);
    return queue->blockHead != NULL &&
            ((queue->blockHead->marks[queue->blockHead->nextDataPacketIndex] == 0 &&
              queue->blockHead->fecHeader.baseSequenceNumber + queue->blockHead->nextDataPacketIndex == queue->nextRtpSequenceNumber)
            || queue->blockHead->allowDiscontinuity);
}

// §REVIEW-1214 U094#5：活的 FEC block 鏈原本沒有上限（RTPA_CACHED_FEC_BLOCK_LIMIT 只限 free list）。已看過亂序
// （receivedOosData）時，head 缺 shard 的 block 要等約 30 ms 才放棄；這段期間對端（RTP 標頭沒認證，猜到音訊埠就能送）
// 灌進大量不同 base 的封包，每包都配一個 block，16-bit 序號空間最多約 8192 個、約 70 MB，留到串流結束。
// 正常的音訊節奏在這段等待裡只會有 1～2 個 block，斷訊後的大跳號由上面的快轉處理，所以超過上限就提早放棄 head
// （走原本逾時放棄的同一條路），讓呼叫端把它抽乾；鏈長維持在上限附近。上限留很大的餘裕（16 個 block 約 320 ms 的音訊）。
// 計數不放進 RtpAudioQueue.h 的結構：那個標頭要和 Sunshine 的副本保持一致（check_commonc_sync 的 (2)）。
#define RTPA_MAX_LIVE_FEC_BLOCKS 16

static bool rtpaLiveBlocksOverLimit(PRTP_AUDIO_QUEUE queue) {
    int count = 0;
    for (PRTPA_FEC_BLOCK b = queue->blockHead; b != NULL; b = b->next) {
        if (++count > RTPA_MAX_LIVE_FEC_BLOCKS) {
            return true;
        }
    }
    return false;
}

static uint32_t pathLagUs;

void RtpaSetPathLagUs(uint32_t lagUs) {
    pathLagUs = lagUs > 100000u ? 100000u : lagUs;
}

static void handleMissingPackets(PRTP_AUDIO_QUEUE queue) {
    // Nothing to do for an empty queue
    if (queue->blockHead == NULL) {
        return;
    }

    // If the packet we're waiting on precedes our earliest FEC block, a previous FEC block was completely lost.
    // We should resynchronize immediately by advancing the queue state to play our oldest block next.
    //
    // NB: We do NOT want to set allowDiscontinuity here, because that will result in playing back the entire
    // FEC block immediately but we've only received a single packet from that block. Worse still, when the
    // remaining packets from this block arrive, they will trigger the OOS detection and kick us out of fast
    // audio recovery mode.
    if (isBefore16(queue->nextRtpSequenceNumber, queue->blockHead->fecHeader.baseSequenceNumber)) {
        // §AUD-PLC-GAP：舊行為直接快轉，被跳過的 data shard 一個 placeholder
        // 都沒有 → 該段無 Opus PLC、時間軸縮短，聽感斷裂放大。改為依跳過
        // 數補發 size=0 placeholder（RtpaGetQueuedPacket 先吐這些，協定與
        // allowDiscontinuity 路徑一致）。data 序號空間跨 block 連續，差值
        // 即跳過的 data shard 數。同步期（尚無播放基準）不補。
        if (!queue->synchronizing) {
            uint32_t skipped = pendingPlcPlaceholders +
                (uint16_t)(queue->blockHead->fecHeader.baseSequenceNumber - queue->nextRtpSequenceNumber);
            pendingPlcPlaceholders = skipped > RTPA_MAX_PLC_PLACEHOLDERS ?
                RTPA_MAX_PLC_PLACEHOLDERS : skipped;
        }
        queue->nextRtpSequenceNumber = queue->blockHead->fecHeader.baseSequenceNumber;
        queue->oldestRtpBaseSequenceNumber = queue->blockHead->fecHeader.baseSequenceNumber;
        return;
    }

    // If we reach this point, we know the next packet resides in the first FEC block we're
    // currently waiting on. In that case, we want to wait at least until we have a second FEC
    // block to give up on the first one. If we don't have a second block now, just keep waiting.
    //
    // §M01-A：這條刻意維持上游原樣（本檔唯一保留的 LC_ASSERT_VT）。同一個條件
    // 在 validateFecBlockState() 用一般 LC_ASSERT 檢查過（「next sequence
    // number must not exceed the first FEC block」那條），而且一定先執行：
    // RtpaAddPacket 先呼叫 queueHasPacketReady()（第一行就是
    // validateFecBlockState），不 ready 才進本函式，中間只有上面 return 的
    // 分支會改狀態。所以那條才是真正的守門點，這條在 debug 版到不了。在「過舊
    // 封包丟棄＋同一 block 內排序」的規則下它是內部不變式，跨 session 的殘留
    // 封包也會先被 oldestRtpBaseSequenceNumber 擋掉。若日後認定它受 host 序號
    // 影響，必須連 validateFecBlockState 那條一起改，否則在 debug 版是死碼。
    LC_ASSERT_VT(isBefore16(queue->nextRtpSequenceNumber, queue->blockHead->fecHeader.baseSequenceNumber + RTPA_DATA_SHARDS));
    if (queue->blockHead == queue->blockTail) {
        return;
    }

    // At this point, we know we've got a second FEC block queued up waiting on the first one to complete.
    // If we've never seen OOS data from this host, we'll assume the first one is lost and skip forward.
    // If we have seen OOS data, we'll wait for a little while longer to see if OOS packets arrive before giving up.
    // §AUDIO-FEC-DELAY：協商成功時，即使沒看過亂序也要等同位包（主機把它延到下一組的資料包之後），等到它該過了為止。
    const bool canWait = pathLagUs != 0 || queue->receivedOosData || (audioFecDelayNegotiated && !audioFecDelayParityPassed(queue));
    bool overLimit = canWait && rtpaLiveBlocksOverLimit(queue);  // §REVIEW-1214 U094#5
    if (overLimit) {
        static uint64_t lastOverLimitLogMs;
        if (rtpaViolationLogAllowed(&lastOverLimitLogMs)) {
            Limelog("[VIPLE-AUDIO] more than %d audio FEC blocks pending - giving up on block %u early\n",
                    RTPA_MAX_LIVE_FEC_BLOCKS, queue->blockHead->fecHeader.baseSequenceNumber);
        }
    }
    // §REVIEW-1224 P5-3：整組的播放時間也要換成微秒。原本兩項的單位不同，實際只等 10 ms 多一點，下一組的第一包通常在 20 ms 之後才到，
    // 等於沒有等過；另一條連線慢 10 ms 以上送來的那一份就救不到。
    // §AUDIO-FEC-DELAY：協商成功的場次等待上限再加主機的延後量，等於「整組時間＋延後量＋10 ms」；
    // 沒協商時延後量是 0，與原本完全相同。
    const uint64_t waitLimitUs =
        ((uint64_t)AudioPacketDuration * RTPA_DATA_SHARDS + RTPQ_OOS_WAIT_TIME_MS) * 1000u +
        (audioFecDelayNegotiated ? audioFecDelayUs() : 0u) + pathLagUs;
    if (!canWait || overLimit ||
            PltGetMicroseconds() - queue->blockHead->queueTimeUs > waitLimitUs) {
        LC_ASSERT(!isBefore16(queue->nextRtpSequenceNumber, queue->blockHead->fecHeader.baseSequenceNumber));

        queue->stats.packetCountFecFailed++;
        Limelog("Unable to recover audio data block %u to %u (%u+%u=%u received < %u needed)\n",
                queue->blockHead->fecHeader.baseSequenceNumber,
                queue->blockHead->fecHeader.baseSequenceNumber + RTPA_DATA_SHARDS - 1,
                queue->blockHead->dataShardsReceived,
                queue->blockHead->fecShardsReceived,
                queue->blockHead->dataShardsReceived + queue->blockHead->fecShardsReceived,
                RTPA_DATA_SHARDS);

        // Return all available audio data even if there are discontinuities
        queue->blockHead->allowDiscontinuity = true;

        LC_ASSERT(queueHasPacketReady(queue));
    }
}

int RtpaAddPacket(PRTP_AUDIO_QUEUE queue, PRTP_PACKET packet, uint16_t length) {
    // §REVIEW-1215 R080：先擋比 RTP 表頭短的封包，下面兩條路都是先讀 packetType 才看長度（目前唯一的呼叫端已先過濾）
    if (length < sizeof(RTP_PACKET)) {
        queue->stats.packetCountInvalid++;
        return 0;
    }

    if (queue->incompatibleServer) {
        // Just feed audio data straight through to the decoder. We lose handling of out-of-order
        // and duplicated packets in this mode, but it shouldn't be a problem for the very small
        // portion of users that are running an ancient GFE or Sunshine version.
        if (packet->packetType == RTP_PAYLOAD_TYPE_AUDIO) {
            return RTPQ_RET_HANDLE_NOW;
        }
        else {
            return 0;
        }
    }

    PRTPA_FEC_BLOCK fecBlock = getFecBlockForRtpPacket(queue, packet, length);
    if (fecBlock == NULL) {
        // Reject the packet
        return 0;
    }

    if (packet->packetType == RTP_PAYLOAD_TYPE_AUDIO) {
        uint16_t pos = packet->sequenceNumber - fecBlock->fecHeader.baseSequenceNumber;

        // This is validated in getFecBlockForRtpPacket()
        LC_ASSERT(pos < RTPA_DATA_SHARDS);

        if (fecBlock->marks[pos]) {
            // If there was a missing data shard, copy the RTP header and packet data into it
            memcpy(fecBlock->dataPackets[pos], packet, length);
            fecBlock->marks[pos] = 0;
            fecBlock->dataShardsReceived++;
        }
        else {
            // This is a duplicate packet - reject it
            return 0;
        }

        // This is the common case - an in-order receive of the next data shard.
        // We handle this quickly by telling the caller to immediately consume it.
        //
        // §REVIEW-1224 P5-3：這一包如果剛好和手上的同位包湊滿可以還原的數量，就走下面的一般路徑：還原後整組一起交出。
        // 走快路的話沒有人再去還原，這一組會一直缺到下一組來了才放棄。平常同位包在資料包之後才到（fecShardsReceived 是 0），照走快路。
        if (packet->sequenceNumber == queue->nextRtpSequenceNumber &&
                (fecBlock->fecShardsReceived == 0 ||
                 fecBlock->dataShardsReceived + fecBlock->fecShardsReceived < RTPA_DATA_SHARDS)) {
            queue->nextRtpSequenceNumber = packet->sequenceNumber + 1;

            // We are going to return this entry, so update the FEC block
            // state to indicate that the caller has already received it.
            fecBlock->nextDataPacketIndex++;

            // If we've returned all packets in this FEC block, free it.
            if (queue->nextRtpSequenceNumber == U16(fecBlock->fecHeader.baseSequenceNumber + RTPA_DATA_SHARDS)) {
                LC_ASSERT(fecBlock == queue->blockHead);
                LC_ASSERT(fecBlock->nextDataPacketIndex == RTPA_DATA_SHARDS);
                freeFecBlockHead(queue);
            }
            else {
                validateFecBlockState(queue);
            }

            return RTPQ_RET_HANDLE_NOW;
        }
    }
    else if (packet->packetType == RTP_PAYLOAD_TYPE_FEC) {
        PAUDIO_FEC_HEADER fecHeader = (PAUDIO_FEC_HEADER)(packet + 1);

        // This is validated in getFecBlockForRtpPacket()
        LC_ASSERT(fecHeader->fecShardIndex < RTPA_FEC_SHARDS);

        if (fecBlock->marks[RTPA_DATA_SHARDS + fecHeader->fecShardIndex]) {
            // If there was a missing FEC shard, copy just the FEC data into it
            memcpy(fecBlock->fecPackets[fecHeader->fecShardIndex], fecHeader + 1, length - sizeof(RTP_PACKET) - sizeof(AUDIO_FEC_HEADER));
            fecBlock->marks[RTPA_DATA_SHARDS + fecHeader->fecShardIndex] = 0;
            fecBlock->fecShardsReceived++;
        }
        else {
            // This is a duplicate packet - reject it
            return 0;
        }
    }
    else {
        // getFecBlockForRtpPacket() would have already failed
        LC_ASSERT(false);
        return 0;
    }

    // Try to complete the FEC block via data shards or data+FEC shards
    LC_ASSERT(fecBlock == queue->blockHead || queue->blockHead != queue->blockTail);
    if (completeFecBlock(queue, fecBlock)) {
        // We completed a FEC block
        fecBlock->fullyReassembled = true;
    }

    // If we still have nothing ready, see if we should skip the missing packets.
    if (!queueHasPacketReady(queue)) {
        handleMissingPackets(queue);
    }

    // §AUD-PLC-GAP：快轉補發的 placeholder 也要讓上層立即來取（即使
    // blockHead 第一包還沒到位），否則 PLC 會被延到下一次 PACKET_READY
    return (queueHasPacketReady(queue) || pendingPlcPlaceholders > 0) ? RTPQ_RET_PACKET_READY : 0;
}

PRTP_PACKET RtpaGetQueuedPacket(PRTP_AUDIO_QUEUE queue, uint16_t customHeaderLength, uint16_t* length) {
    validateFecBlockState(queue);

    // §AUD-PLC-GAP：先吐出整塊全滅快轉補發的 placeholder（時間軸上位於
    // blockHead 之前），size=0 協定與下方 allowDiscontinuity 路徑一致
    if (pendingPlcPlaceholders > 0) {
        PRTP_PACKET lostPacket = malloc(customHeaderLength);
        if (lostPacket == NULL) {
            return NULL;
        }

        pendingPlcPlaceholders--;
        *length = 0;
        return lostPacket;
    }

    // If we're returning audio data even with discontinuities, we'll fill in blank entries
    // for packets that were lost and could not be recovered.
    if (queue->blockHead != NULL && queue->blockHead->allowDiscontinuity) {
        PRTPA_FEC_BLOCK nextBlock = queue->blockHead;
        PRTP_PACKET lostPacket;

        LC_ASSERT(nextBlock->fecHeader.baseSequenceNumber + nextBlock->nextDataPacketIndex == queue->nextRtpSequenceNumber);
        if (nextBlock->marks[nextBlock->nextDataPacketIndex]) {
            // This packet is missing. Return an empty entry to let the caller
            // know to perform packet loss concealment for this frame.
            lostPacket = malloc(customHeaderLength);
            if (lostPacket == NULL) {
                return NULL;
            }

            // Lost packet placeholder entries have no associated data
            *length = 0;

            // Move on to the next data shard
            nextBlock->nextDataPacketIndex++;
            queue->nextRtpSequenceNumber++;
        }
        else {
            lostPacket = NULL;
            LC_ASSERT(queueHasPacketReady(queue));
        }

        // If we've read everything from this FEC block, remove and free it
        if (nextBlock->nextDataPacketIndex == RTPA_DATA_SHARDS) {
            freeFecBlockHead(queue);
        }
        else {
            validateFecBlockState(queue);
        }

        if (lostPacket != NULL) {
            return lostPacket;
        }
    }

    // Return the next RTP sequence number by indexing into the most recent FEC block
    if (queueHasPacketReady(queue)) {
        PRTPA_FEC_BLOCK nextBlock = queue->blockHead;
        PRTP_PACKET packet = malloc(customHeaderLength + sizeof(RTP_PACKET) + nextBlock->blockSize);
        if (packet == NULL) {
            return NULL;
        }

        *length = nextBlock->blockSize + sizeof(RTP_PACKET);
        memcpy((uint8_t*)packet + customHeaderLength, nextBlock->dataPackets[nextBlock->nextDataPacketIndex], *length);
        nextBlock->nextDataPacketIndex++;

        queue->nextRtpSequenceNumber++;

        // If we've read everything from this FEC block, remove and free it
        if (nextBlock->nextDataPacketIndex == RTPA_DATA_SHARDS) {
            freeFecBlockHead(queue);
        }
        else {
            validateFecBlockState(queue);
        }

        return packet;
    }

    return NULL;
}
