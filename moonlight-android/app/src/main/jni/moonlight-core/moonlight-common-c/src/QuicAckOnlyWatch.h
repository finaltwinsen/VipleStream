#pragma once

#include <picoquic.h>
#include <picoquic_internal.h>

#include "QuicLossPolicy.h"

// §Q-LOSS-ACKONLY：數出 picoquic 把多少「純 ACK、對方還沒 ACK 到它後面」的封包當成遺失丟掉。
//
// picoquic 沒有分開計數。prepare 期間離開待確認清單的封包都是判成遺失的，所以在 picoquic_prepare_next_packet
// 前後各數一次，少掉的就是。（收到 ACK 時 picoquic_incoming_packet 也會判遺失，那裡不數、照算遺失。）
//
// 有兩條以上的路徑時，探測逾時會把整條路徑的待確認封包連同純 ACK 一起移到「偵測假遺失」的清單
// （picoquic_retransmit_path_packet_queue），之後對方 ACK 到就會算進 spurious。這些不可以再算成「不知道」，
// 不然同一個封包會扣兩次、把真的遺失蓋掉。
// 呼叫端要一直握著 picoquicMutex，中間不可以呼叫 picoquic_incoming_packet。

typedef struct _QUIC_ACKONLY_SNAP {
    int count;
    struct {
        uint64_t pathId;
        uint64_t sendSequence;   // 之後才送出的封包不算
        uint64_t nbRetransmit;
        uint64_t pending;
        uint64_t spuriousQueue;  // 偵測假遺失的清單長度；prepare 期間只會變長
    } path[PICOQUIC_NB_PATH_TARGET];
} QUIC_ACKONLY_SNAP;

static inline picoquic_packet_context_t* quicAppPacketContext(picoquic_cnx_t* cnx, picoquic_path_t* path)
{
    return cnx->is_multipath_enabled ? &path->pkt_ctx : &cnx->pkt_ctx[picoquic_packet_context_application];
}

static inline int quicPacketIsAckOnly(const picoquic_packet_t* p)
{
    size_t index = p->offset;

    if (p->is_evaluated)
        return !p->is_ack_eliciting;
    if (p->is_ack_trap || p->is_mtu_probe)
        return 0;
    while (index < p->length) {
        size_t frameLen = 0;
        int pureAck = 0;
        if (picoquic_skip_frame(&p->bytes[index], p->length - index, &frameLen, &pureAck) != 0 ||
                !pureAck || frameLen == 0)
            return 0;
        index += frameLen;
    }
    return 1;
}

// 這次 prepare 才移進偵測假遺失清單（最新的在前面）的純 ACK 封包數；序號條件和待確認清單相同。
static inline uint64_t quicCountTrackedAckOnly(picoquic_packet_context_t* pktCtx, uint64_t seqLimit, uint64_t queueBefore)
{
    uint64_t n = 0;
    uint64_t added = pktCtx->retransmitted_queue_size > queueBefore ? pktCtx->retransmitted_queue_size - queueBefore : 0;
    for (picoquic_packet_t* p = pktCtx->retransmitted_newest; p != NULL && added > 0; p = p->packet_next, added--) {
        if (p->sequence_number < seqLimit &&
                (pktCtx->highest_acknowledged == UINT64_MAX || p->sequence_number > pktCtx->highest_acknowledged) &&
                quicPacketIsAckOnly(p))
            n++;
    }
    return n;
}

// 待確認清單裡，序號小於 seqLimit、排在對方 ACK 過的最大序號之後的純 ACK 封包數。
static inline uint64_t quicCountPendingAckOnly(picoquic_packet_context_t* pktCtx, uint64_t seqLimit)
{
    uint64_t n = 0;
    for (picoquic_packet_t* p = pktCtx->pending_first; p != NULL; p = p->packet_next) {
        if (p->sequence_number >= seqLimit)
            break;
        // highest_acknowledged 還沒收過 ACK 時是 UINT64_MAX
        if (pktCtx->highest_acknowledged != UINT64_MAX && p->sequence_number <= pktCtx->highest_acknowledged)
            continue;
        if (quicPacketIsAckOnly(p))
            n++;
    }
    return n;
}

static inline void quicAckOnlySnapshot(picoquic_cnx_t* cnx, QUIC_ACKONLY_SNAP* snap)
{
    snap->count = 0;
    if (cnx == NULL || picoquic_get_cnx_state(cnx) != picoquic_state_ready)
        return;
    for (int i = 0; i < cnx->nb_paths && snap->count < PICOQUIC_NB_PATH_TARGET; i++) {
        picoquic_path_t* path = cnx->path[i];
        // 沒開 multipath 時所有路徑共用一份，只數第一條
        if (path == NULL || (!cnx->is_multipath_enabled && i > 0))
            continue;
        picoquic_packet_context_t* pktCtx = quicAppPacketContext(cnx, path);
        int k = snap->count++;
        snap->path[k].pathId = path->unique_path_id;
        snap->path[k].sendSequence = pktCtx->send_sequence;
        snap->path[k].nbRetransmit = path->nb_retransmit;
        snap->path[k].pending = quicCountPendingAckOnly(pktCtx, pktCtx->send_sequence);
        snap->path[k].spuriousQueue = pktCtx->retransmitted_queue_size;
    }
}

// prepare 之後呼叫：第 k 條路徑這次有幾個封包要當成「不知道」。路徑已經不在時回 0。
static inline uint64_t quicAckOnlyUnjudged(picoquic_cnx_t* cnx, const QUIC_ACKONLY_SNAP* snap, int k)
{
    if (snap->path[k].pending == 0 || !quicAckOnlyExpiryIsUnjudged(snap->path[k].nbRetransmit))
        return 0;
    for (int i = 0; i < cnx->nb_paths; i++) {
        picoquic_path_t* path = cnx->path[i];
        if (path != NULL && path->unique_path_id == snap->path[k].pathId) {
            picoquic_packet_context_t* pktCtx = quicAppPacketContext(cnx, path);
            uint64_t left = quicCountPendingAckOnly(pktCtx, snap->path[k].sendSequence) +
                quicCountTrackedAckOnly(pktCtx, snap->path[k].sendSequence, snap->path[k].spuriousQueue);
            return snap->path[k].pending > left ? snap->path[k].pending - left : 0;
        }
    }
    return 0;
}
