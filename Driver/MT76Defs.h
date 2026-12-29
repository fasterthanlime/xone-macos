// SPDX-License-Identifier: GPL-2.0-or-later
//
// MT7612U register and MCU definitions ported from:
// https://github.com/dlundqvist/xone (transport/mt76_defs.h, transport/mt76.h)
// Originally based on Linux mt76 (Felix Fietkau, Lorenzo Bianconi, Stanislaw Gruszka)
// and xone (Severin von Wnuck-Lipinski).
#pragma once
#include <stdint.h>

namespace mt76 {

// USB endpoints on Microsoft Xbox Wireless Adapter (045e:02e6 / 045e:02fe)
constexpr uint8_t kEpInWlan = 0x84;   // Bulk IN (EP 4)
constexpr uint8_t kEpInCmd  = 0x85;   // Bulk IN (EP 5)
constexpr uint8_t kEpOut    = 0x04;   // Bulk OUT (EP 4)

constexpr uint16_t kPidGen1 = 0x02E6;
constexpr uint16_t kPidGen2 = 0x02FE;

// USB vendor control request codes
constexpr uint8_t kVendDevMode    = 0x01;
constexpr uint8_t kVendMultiWrite = 0x06;
constexpr uint8_t kVendMultiRead  = 0x07;
constexpr uint8_t kVendWriteCfg   = 0x46;
constexpr uint8_t kVendReadCfg    = 0x47;

// Flag OR'd into register address to select CFG vendor requests instead of MULTI
constexpr uint32_t kVendTypeCfg = 1U << 30;

// Registers
constexpr uint32_t kAsicVersion          = 0x0000;
constexpr uint32_t kEfuseCtrl            = 0x0024;
constexpr uint32_t kEfuseCtrlModeMask    = 0x000000C0;
constexpr uint32_t kEfuseCtrlAinMask     = 0x03FF0000;
constexpr uint32_t kEfuseCtrlKick        = 1U << 30;
constexpr uint32_t kEfuseDataBase        = 0x0028;

constexpr uint32_t kRfPatch              = 0x0130;
constexpr uint32_t kFceDmaAddr           = 0x0230;
constexpr uint32_t kFceDmaLen            = 0x0234;
constexpr uint32_t kFcePseCtrl           = 0x0800;
constexpr uint32_t kTxCpuFromFceBasePtr  = 0x09A0;
constexpr uint32_t kTxCpuFromFceMaxCount = 0x09A4;
constexpr uint32_t kTxCpuFromFceCpuIdx   = 0x09A8;
constexpr uint32_t kFcePdmaGlobalConf    = 0x09C4;
constexpr uint32_t kFceSkipFs            = 0x0A6C;
constexpr uint32_t kMacSysCtrl           = 0x1004;

constexpr uint32_t kUsbU3DmaCfg          = 0x9018;
constexpr uint32_t kUsbDmaCfgRxBulkEn    = 1U << 22;
constexpr uint32_t kUsbDmaCfgTxBulkEn    = 1U << 23;

// eFuse fields
constexpr uint16_t kEeMacAddr            = 0x0004;

// Firmware loading constants
constexpr uint16_t kFwReset              = 0x0001;
constexpr uint16_t kFwLoadIvb            = 0x0012;
constexpr uint32_t kFwIlmOffset          = 0x080000;
constexpr uint32_t kFwDlmOffset          = 0x110800;
constexpr uint32_t kFwChunkSize          = 0x3800;
constexpr uint32_t kCmdHdrLen            = 4;
constexpr uint32_t kDrainLen             = 0x1000;

// MCU command header fields (little-endian uint32_t)
constexpr uint32_t kMcuMsgTypeCmd        = 1U << 30;
constexpr uint32_t kCpuTxPort            = 2U;

struct __attribute__((packed)) FwHeader {
    uint32_t ilmLen;
    uint32_t dlmLen;
    uint16_t buildVer;
    uint16_t fwVer;
    uint8_t  pad[4];
    char     buildTime[16];
};

static_assert(sizeof(FwHeader) == 32, "mt76::FwHeader must be 32 bytes");

}  // namespace mt76
