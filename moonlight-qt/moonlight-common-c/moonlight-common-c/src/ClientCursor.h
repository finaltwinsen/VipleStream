// §CLIENT-CURSOR：主機的游標由觀看端的系統指標顯示，影像裡不畫。
//
// 為什麼：游標畫進影像時，它只跟串流的張數走，補幀的動作向量也抓不到這麼小又快的東西；而且要等
// 擷取、編碼、網路與解碼才看得到。改由觀看端自己的指標顯示，就跟螢幕更新率一樣順，也沒有這段延遲。
//
// 協商：/launch、/resume 帶 clientCursor=1，主機回 <VipleStreamClientCursor>1 才算數（VR 場次不提）。
// 主機告訴觀看端：游標現在的狀態與形狀（0x5516）。觀看端告訴主機：影像裡要不要畫（0x5517）。
// 一開始影像裡照常有游標；觀看端收齊形狀、換好自己的指標後才要求不要畫，任何一步沒走到都跟以前一樣。
//
// 0x5516（主機→觀看端，RELIABLE，little-endian），[0] 版本（1）、[1] 種類：
//   種類 1 狀態，固定 16 位元組：
//     [2] 狀態（VIPLE_CC_STATE_*）  [3] 保留（0）  [4..5] 目前形狀的編號（0＝還沒有）
//     [6..7] 位置 x  [8..9] 位置 y（在串流畫面內的比例，0..65535；只在切換的那一刻用來放指標）
//     [10..11] 主機螢幕寬  [12..13] 高（像素，算游標縮放用）  [14..15] 保留（0）
//   種類 2 形狀的一段，20 位元組檔頭＋資料：
//     [2..3] 保留（0）  [4..5] 編號（1..65535，內容不同就不同號）  [6..7] 寬  [8..9] 高（1..VIPLE_CC_MAX_DIM）
//     [10..11] 熱點 x  [12..13] 熱點 y（小於寬、高）  [14..17] 這一段的起點（位元組）  [18..19] 這一段的長度
//     資料是 BGRA、不預乘、由上往下、沒有補齊，全長＝寬×高×4；各段依序送，起點連續。
//   狀態或編號變了就送。觀看端還沒自己畫、狀態是 FREE 時，位置變了也重送（每 100 ms 最多一次），
//   觀看端在按鍵放開或焦點回來那一刻才切過去，指標才放得準。
//   主機先送完形狀，才送引用它的狀態。同一個編號在一場裡只送一次；觀看端至少留最近 VIPLE_CC_CACHE 個，
//   主機用同樣的「最近用過」規則，超出的重新送（編號不變）。
// 0x5517（觀看端→主機，RELIABLE），固定 4 位元組：[0] 版本（1）  [1] 1＝影像裡不要畫游標、0＝要畫  [2..3] 保留（0）
//
// 純編碼與解析，不碰全域狀態。主機端在 Sunshine/src/client_cursor.h，兩邊的長度與範圍要一致。
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define VIPLE_CC_S2C_PTYPE 0x5516
#define VIPLE_CC_C2S_PTYPE 0x5517
#define VIPLE_CC_WIRE_VERSION 1
#define VIPLE_CC_KIND_STATE 1
#define VIPLE_CC_KIND_SHAPE 2
#define VIPLE_CC_STATE_SIZE 16
#define VIPLE_CC_SHAPE_HEADER_SIZE 20
#define VIPLE_CC_SHAPE_CHUNK_MAX 1024
#define VIPLE_CC_C2S_SIZE 4
#define VIPLE_CC_MAX_DIM 128
#define VIPLE_CC_CACHE 16

#define VIPLE_CC_STATE_UNKNOWN 0  // 主機看不出來：影像裡照畫
#define VIPLE_CC_STATE_FREE 1     // 看得見、可以自由移動：觀看端可以用自己的指標
#define VIPLE_CC_STATE_HIDDEN 2   // 程式把它藏起來：觀看端鎖住滑鼠、送相對移動
#define VIPLE_CC_STATE_CAPTURED 3 // 看得見，但程式一直把它拉回去或關在小範圍：同 HIDDEN，影像裡照畫

typedef struct {
    uint8_t state;
    uint16_t shapeId;
    uint16_t x;
    uint16_t y;
    uint16_t displayWidth;
    uint16_t displayHeight;
} VipleCcState;

typedef struct {
    uint16_t shapeId;
    uint16_t width;
    uint16_t height;
    uint16_t hotX;
    uint16_t hotY;
    uint32_t offset;
    uint16_t length;
    const uint8_t* data;  // 指向輸入緩衝區，呼叫端要在它失效前複製
} VipleCcShapeChunk;

static inline uint16_t vipleCcGetU16(const uint8_t* p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static inline void vipleCcPutU16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

// 比版本 1 長的狀態訊息照樣收（以後在尾巴加欄位）。
static inline bool vipleCcParseState(const uint8_t* p, int length, VipleCcState* out)
{
    if (length < VIPLE_CC_STATE_SIZE || p[0] != VIPLE_CC_WIRE_VERSION || p[1] != VIPLE_CC_KIND_STATE) {
        return false;
    }
    out->state = p[2] <= VIPLE_CC_STATE_CAPTURED ? p[2] : VIPLE_CC_STATE_UNKNOWN;
    out->shapeId = vipleCcGetU16(p + 4);
    out->x = vipleCcGetU16(p + 6);
    out->y = vipleCcGetU16(p + 8);
    out->displayWidth = vipleCcGetU16(p + 10);
    out->displayHeight = vipleCcGetU16(p + 12);
    return true;
}

static inline bool vipleCcParseShape(const uint8_t* p, int length, VipleCcShapeChunk* out)
{
    if (length < VIPLE_CC_SHAPE_HEADER_SIZE || p[0] != VIPLE_CC_WIRE_VERSION || p[1] != VIPLE_CC_KIND_SHAPE) {
        return false;
    }
    out->shapeId = vipleCcGetU16(p + 4);
    out->width = vipleCcGetU16(p + 6);
    out->height = vipleCcGetU16(p + 8);
    out->hotX = vipleCcGetU16(p + 10);
    out->hotY = vipleCcGetU16(p + 12);
    out->offset = (uint32_t)vipleCcGetU16(p + 14) | ((uint32_t)vipleCcGetU16(p + 16) << 16);
    out->length = vipleCcGetU16(p + 18);
    out->data = p + VIPLE_CC_SHAPE_HEADER_SIZE;
    if (out->shapeId == 0 || out->width == 0 || out->height == 0 || out->width > VIPLE_CC_MAX_DIM ||
        out->height > VIPLE_CC_MAX_DIM || out->hotX >= out->width || out->hotY >= out->height) {
        return false;
    }
    const uint32_t total = (uint32_t)out->width * out->height * 4;
    return out->length > 0 && out->length <= VIPLE_CC_SHAPE_CHUNK_MAX &&
           length - VIPLE_CC_SHAPE_HEADER_SIZE >= out->length &&
           out->offset < total && out->length <= total - out->offset;
}

static inline void vipleCcEncodeDraw(bool clientDraws, uint8_t* out)
{
    memset(out, 0, VIPLE_CC_C2S_SIZE);
    out[0] = VIPLE_CC_WIRE_VERSION;
    out[1] = clientDraws ? 1 : 0;
}
