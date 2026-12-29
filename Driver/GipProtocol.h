// SPDX-License-Identifier: GPL-2.0-or-later
//
// Xbox One / Series GIP (Game Input Protocol) framing & HID report translation
// ported from https://github.com/dlundqvist/xone (bus/protocol.c, driver/gamepad.c).
#pragma once
#include <stdint.h>
#include <string.h>

namespace gip {

constexpr uint32_t kHidReportSize = 17;  // Xbox Wireless Controller (045e:02fd) Report 1

enum Command : uint8_t {
    kCmdAcknowledge  = 0x01,
    kCmdAnnounce     = 0x02,
    kCmdStatus       = 0x03,
    kCmdIdentify     = 0x04,
    kCmdPower        = 0x05,
    kCmdAuthenticate = 0x06,
    kCmdVirtualKey   = 0x07,
    kCmdRumble       = 0x09,
    kCmdLed          = 0x0A,
    kCmdInput        = 0x20,
};

enum Option : uint8_t {
    kOptAcknowledge = 1U << 4,
    kOptInternal    = 1U << 5,
    kOptChunkStart  = 1U << 6,
    kOptChunk       = 1U << 7,
};

struct Header {
    uint8_t  command;
    uint8_t  options;
    uint8_t  sequence;
    uint32_t packetLength;
    uint32_t chunkOffset;
};

struct __attribute__((packed)) InputPacket {
    uint16_t buttons;
    uint16_t triggerLeft;
    uint16_t triggerRight;
    int16_t  stickLeftX;
    int16_t  stickLeftY;
    int16_t  stickRightX;
    int16_t  stickRightY;
};
static_assert(sizeof(InputPacket) == 14, "gip::InputPacket must be 14 bytes");

struct __attribute__((packed)) RumblePacket {
    uint8_t unknown;
    uint8_t motors;
    uint8_t leftTrigger;
    uint8_t rightTrigger;
    uint8_t left;
    uint8_t right;
    uint8_t duration;
    uint8_t delay;
    uint8_t repeat;
};
static_assert(sizeof(RumblePacket) == 9, "gip::RumblePacket must be 9 bytes");

inline uint32_t decodeVarint(const uint8_t *data, uint32_t len, uint32_t *val) {
    *val = 0;
    uint32_t i = 0;
    for (; i < 4 && i < len; i++) {
        *val |= static_cast<uint32_t>(data[i] & 0x7FU) << (i * 7);
        if ((data[i] & 0x80U) == 0) {
            return i + 1;
        }
    }
    return i;
}

inline uint32_t decodeHeader(const uint8_t *data, uint32_t len, Header *hdr) {
    if (!data || !hdr || len < 4) return 0;
    uint32_t pos = 0;
    hdr->command = data[pos++];
    hdr->options = data[pos++];
    hdr->sequence = data[pos++];
    hdr->packetLength = 0;
    hdr->chunkOffset = 0;
    pos += decodeVarint(data + pos, len - pos, &hdr->packetLength);
    if (hdr->options & kOptChunk) {
        if (pos >= len) return 0;
        pos += decodeVarint(data + pos, len - pos, &hdr->chunkOffset);
    }
    return pos;
}

// Encodes a single-chunk GIP header (payloadLen <= 58 -> always 4 bytes).
inline uint32_t encodeSimpleHeader(uint8_t out[4], uint8_t cmd, uint8_t opts, uint8_t seq,
                                   uint8_t payloadLen) {
    out[0] = cmd;
    out[1] = opts;
    out[2] = seq;
    out[3] = static_cast<uint8_t>(payloadLen & 0x7FU);
    return 4;
}

// Translates a GIP 0x20 input packet + Guide button state into macOS Xbox Wireless Controller
// (045e:02fd) Report ID 1 (17 bytes).
inline void translateInput(uint8_t out[kHidReportSize], const InputPacket &in, bool guideDown) {
    static const uint8_t kDpad[16] = {0, 1, 5, 0, 7, 8, 6, 7, 3, 2, 4, 3, 0, 1, 5, 0};

    out[0] = 1;  // Report ID 1

    // Sticks: GIP is signed -32768..32767 (up positive); HID is unsigned 0..65535 (down positive).
    auto putStickX = [&](int offset, int16_t v) {
        uint16_t u = static_cast<uint16_t>(static_cast<int32_t>(v) + 32768);
        out[offset]     = static_cast<uint8_t>(u & 0xFFU);
        out[offset + 1] = static_cast<uint8_t>(u >> 8);
    };
    auto putStickY = [&](int offset, int16_t v) {
        uint16_t u = static_cast<uint16_t>(32767 - static_cast<int32_t>(v));
        out[offset]     = static_cast<uint8_t>(u & 0xFFU);
        out[offset + 1] = static_cast<uint8_t>(u >> 8);
    };
    putStickX(1, in.stickLeftX);
    putStickY(3, in.stickLeftY);
    putStickX(5, in.stickRightX);
    putStickY(7, in.stickRightY);

    // Triggers: GIP is 10-bit 0..1023, matching HID Report 1 directly.
    uint16_t lt = in.triggerLeft > 1023 ? 1023 : in.triggerLeft;
    uint16_t rt = in.triggerRight > 1023 ? 1023 : in.triggerRight;
    out[9]  = static_cast<uint8_t>(lt & 0xFFU);
    out[10] = static_cast<uint8_t>((lt >> 8) & 0x03U);
    out[11] = static_cast<uint8_t>(rt & 0xFFU);
    out[12] = static_cast<uint8_t>((rt >> 8) & 0x03U);

    // D-pad: GIP bits 8..11 are U, D, L, R -> matches kDpad index directly.
    const uint16_t b = in.buttons;
    out[13] = kDpad[(b >> 8) & 0x0FU];

    // Byte 14: A(0), B(1), -(2), X(3), Y(4), -(5), LB(6), RB(7)
    uint8_t b14 = 0;
    if (b & (1U << 4))  b14 |= 0x01;  // A
    if (b & (1U << 5))  b14 |= 0x02;  // B
    if (b & (1U << 6))  b14 |= 0x08;  // X
    if (b & (1U << 7))  b14 |= 0x10;  // Y
    if (b & (1U << 12)) b14 |= 0x40;  // LB
    if (b & (1U << 13)) b14 |= 0x80;  // RB
    out[14] = b14;

    // Byte 15: Start/Menu(3), Guide(4), L3(5), R3(6)
    uint8_t b15 = 0;
    if (b & (1U << 2))  b15 |= 0x08;  // Menu / Start
    if (guideDown)      b15 |= 0x10;  // Guide
    if (b & (1U << 14)) b15 |= 0x20;  // L3
    if (b & (1U << 15)) b15 |= 0x40;  // R3
    out[15] = b15;

    // Byte 16: View / Back (0)
    out[16] = (b & (1U << 3)) ? 0x01 : 0x00;
}

// Parses macOS Xbox Wireless Controller Output Report 3 (rumble) into a GIP 0x09 RumblePacket.
inline bool translateRumble(const uint8_t *report, uint64_t length, RumblePacket *out) {
    if (!report || !out || length < 6 || report[0] != 0x03) return false;
    memset(out, 0, sizeof(*out));
    out->motors = report[1] & 0x0FU;
    if (length >= 7 && report[6] == 0) {
        out->motors = 0x0F;
        out->duration = 0xFF;
        out->repeat = 0xEB;
        return true;
    }
    auto clamp100 = [](uint8_t v) -> uint8_t { return v > 100 ? 100 : v; };
    out->leftTrigger  = (out->motors & 0x08) ? clamp100(report[2]) : 0;
    out->rightTrigger = (out->motors & 0x04) ? clamp100(report[3]) : 0;
    out->left         = (out->motors & 0x02) ? clamp100(report[4]) : 0;
    out->right        = (out->motors & 0x01) ? clamp100(report[5]) : 0;
    out->duration     = (length >= 7) ? report[6] : 0xFF;
    out->delay        = (length >= 8) ? report[7] : 0x00;
    out->repeat       = (length >= 9) ? report[8] : 0x00;
    return true;
}

}  // namespace gip
