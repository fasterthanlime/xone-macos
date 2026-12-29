// SPDX-License-Identifier: GPL-2.0-or-later
//
// MT7612U register, MCU, and 802.11 frame definitions ported from:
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

constexpr uint32_t kLenCmdPkt  = 0x0654;
constexpr uint32_t kLenWlanPkt = 0x8400;

constexpr uint32_t kNumChannels = 12;
constexpr uint32_t kMaxClients  = 16;
constexpr uint32_t kNumWcid     = 17;  // WCID 0 unused, clients 1..16
constexpr uint32_t kWcidKeyLen  = 16;

// 802.11 frame control fields (little-endian)
constexpr uint16_t kFcFtypeMask  = 0x000C;
constexpr uint16_t kFcStypeMask  = 0x00F0;
constexpr uint16_t kFcFtypeMgmt  = 0x0000;
constexpr uint16_t kFcFtypeData  = 0x0008;
constexpr uint16_t kFcStypeAssocReq  = 0x0000;
constexpr uint16_t kFcStypeAssocResp = 0x0010;
constexpr uint16_t kFcStypeReserved  = 0x0070;  // Xbox Wireless management subtype
constexpr uint16_t kFcStypeBeacon    = 0x0080;
constexpr uint16_t kFcStypeDisassoc  = 0x00A0;
constexpr uint16_t kFcStypeQosData   = 0x0080;
constexpr uint16_t kFcFromDs     = 0x0200;
constexpr uint16_t kFcProtected  = 0x4000;

// USB vendor control request codes
constexpr uint8_t kVendDevMode    = 0x01;
constexpr uint8_t kVendMultiWrite = 0x06;
constexpr uint8_t kVendMultiRead  = 0x07;
constexpr uint8_t kVendWriteCfg   = 0x46;
constexpr uint8_t kVendReadCfg    = 0x47;

// Flag OR'd into register address to select CFG vendor requests instead of MULTI
constexpr uint32_t kVendTypeCfg = 1U << 30;

// Core registers
constexpr uint32_t kAsicVersion          = 0x0000;
constexpr uint32_t kCmbCtrl              = 0x0020;
constexpr uint32_t kEfuseCtrl            = 0x0024;
constexpr uint32_t kEfuseCtrlModeMask    = 0x000000C0;
constexpr uint32_t kEfuseCtrlAinMask     = 0x03FF0000;
constexpr uint32_t kEfuseCtrlKick        = 1U << 30;
constexpr uint32_t kEfuseDataBase        = 0x0028;
constexpr uint32_t kLdoCtrl1             = 0x0070;

constexpr uint32_t kXoCtrl5              = 0x0114;
constexpr uint32_t kXoCtrl5C2ValMask     = 0x00007F00;
constexpr uint32_t kXoCtrl6              = 0x0118;
constexpr uint32_t kXoCtrl6C2Ctrl        = 0x00007F00;
constexpr uint32_t kRfPatch              = 0x0130;

constexpr uint32_t kWpdmaGloCfg          = 0x0208;
constexpr uint32_t kWmmAifsn             = 0x0214;
constexpr uint32_t kWmmCwmin             = 0x0218;
constexpr uint32_t kWmmCwmax             = 0x021C;
constexpr uint32_t kFceDmaAddr           = 0x0230;
constexpr uint32_t kFceDmaLen            = 0x0234;
constexpr uint32_t kUsbDmaCfg            = 0x0238;
constexpr uint32_t kTsoCtrl              = 0x0250;

constexpr uint32_t kPbfSysCtrl           = 0x0400;
constexpr uint32_t kPbfCfg               = 0x0404;
constexpr uint32_t kPbfTxMaxPcnt         = 0x0408;

constexpr uint32_t kRfBypass0            = 0x0504;
constexpr uint32_t kRfSetting0           = 0x050C;

constexpr uint32_t kFcePseCtrl           = 0x0800;
constexpr uint32_t kFceL2Stuff           = 0x080C;
constexpr uint32_t kTxCpuFromFceBasePtr  = 0x09A0;
constexpr uint32_t kTxCpuFromFceMaxCount = 0x09A4;
constexpr uint32_t kTxCpuFromFceCpuIdx   = 0x09A8;
constexpr uint32_t kFcePdmaGlobalConf    = 0x09C4;
constexpr uint32_t kPauseEnableControl1  = 0x0A38;
constexpr uint32_t kFceSkipFs            = 0x0A6C;

constexpr uint32_t kMacSysCtrl           = 0x1004;
constexpr uint32_t kMacSysCtrlResetCsr   = 1U << 0;
constexpr uint32_t kMacSysCtrlResetBbp   = 1U << 1;
constexpr uint32_t kMacSysCtrlEnableTx   = 1U << 2;
constexpr uint32_t kMacSysCtrlEnableRx   = 1U << 3;

constexpr uint32_t kMacAddrDw0           = 0x1008;
constexpr uint32_t kMacBssidDw0          = 0x1010;
constexpr uint32_t kMaxLenCfg            = 0x1018;
constexpr uint32_t kAmpduMaxLen20M1S     = 0x1030;
constexpr uint32_t kAmpduMaxLen20M2S     = 0x1034;

constexpr uint32_t kXifsTimeCfg          = 0x1100;
constexpr uint32_t kBkoffSlotCfg         = 0x1104;
constexpr uint32_t kChTimeCfg            = 0x110C;
constexpr uint32_t kBeaconTimeCfg        = 0x1114;
constexpr uint32_t kBeaconTimeCfgTimerEn = 1U << 16;
constexpr uint32_t kBeaconTimeCfgSyncAp  = 3U << 17;  // MT_BEACON_TIME_CFG_SYNC_MODE = GENMASK(18, 17)
constexpr uint32_t kBeaconTimeCfgTbttEn  = 1U << 19;
constexpr uint32_t kBeaconTimeCfgBcnTx   = 1U << 20;

constexpr uint32_t kPwrPinCfg            = 0x1204;
constexpr uint32_t kRfPaModeAdj0         = 0x1228;
constexpr uint32_t kRfPaModeAdj1         = 0x122C;
constexpr uint32_t kDacclkEnDlyCfg       = 0x1264;

constexpr uint32_t kEdcaCfgBase          = 0x1300;
constexpr uint32_t kTxPinCfg             = 0x1328;
constexpr uint32_t kTxSwCfg0             = 0x1330;
constexpr uint32_t kTxSwCfg1             = 0x1334;
constexpr uint32_t kTxopCtrlCfg          = 0x1340;
constexpr uint32_t kTxRtsCfg             = 0x1344;
constexpr uint32_t kTxTimeoutCfg         = 0x1348;
constexpr uint32_t kTxRetryCfg           = 0x134C;
constexpr uint32_t kCckProtCfg           = 0x1364;
constexpr uint32_t kOfdmProtCfg          = 0x1368;
constexpr uint32_t kMm20ProtCfg          = 0x136C;
constexpr uint32_t kGf20ProtCfg          = 0x1374;
constexpr uint32_t kGf40ProtCfg          = 0x1378;
constexpr uint32_t kExpAckTime           = 0x1380;
constexpr uint32_t kTx0RfGainCorr        = 0x13A0;
constexpr uint32_t kTx1RfGainCorr        = 0x13A4;
constexpr uint32_t kTxAlcCfg2            = 0x13A8;
constexpr uint32_t kTxAlcCfg3            = 0x13AC;
constexpr uint32_t kTxAlcCfg0            = 0x13B0;
constexpr uint32_t kTxAlcCfg4            = 0x13C0;
constexpr uint32_t kTxProtCfg6           = 0x13E0;
constexpr uint32_t kTxProtCfg7           = 0x13E4;
constexpr uint32_t kTxProtCfg8           = 0x13E8;
constexpr uint32_t kPifsTxCfg            = 0x13EC;

constexpr uint32_t kRxFiltrCfg           = 0x1400;
constexpr uint32_t kAutoRspCfg           = 0x1404;
constexpr uint32_t kLegacyBasicRate      = 0x1408;
constexpr uint32_t kHtBasicRate          = 0x140C;
constexpr uint32_t kExtCcaCfg            = 0x141C;
constexpr uint32_t kPnPadMode            = 0x150C;
constexpr uint32_t kTxopHldrEt           = 0x1608;

constexpr uint32_t kBbpAgcBase           = 0x2300;
constexpr uint32_t kBbpAgc8              = kBbpAgcBase + (8U << 2);
constexpr uint32_t kBbpAgc9              = kBbpAgcBase + (9U << 2);

constexpr uint32_t kWcidAddrBase         = 0x1800;
constexpr uint32_t kWcidKeyBase          = 0x8000;
constexpr uint32_t kWcidIvBase           = 0xA000;
constexpr uint32_t kWcidAttrBase         = 0xA800;
constexpr uint32_t kSkeyBase0            = 0xAC00;
constexpr uint32_t kSkeyModeBase0        = 0xB000;
constexpr uint32_t kSkeyModeBase1        = 0xB3F0;
constexpr uint32_t kSkeyBase1            = 0xB400;
constexpr uint32_t kBeaconBase           = 0xC000;

constexpr uint32_t kUsbU3DmaCfg          = 0x9018;
constexpr uint32_t kUsbDmaCfgRxBulkEn    = 1U << 22;
constexpr uint32_t kUsbDmaCfgTxBulkEn    = 1U << 23;

constexpr uint32_t kMcuMemmapWlan        = 0x410000;

inline constexpr uint32_t wcidAddr(uint8_t n) { return kWcidAddrBase + static_cast<uint32_t>(n) * 8U; }
inline constexpr uint32_t wcidKey(uint8_t n)  { return kWcidKeyBase  + static_cast<uint32_t>(n) * 32U; }
inline constexpr uint32_t wcidIv(uint8_t n)   { return kWcidIvBase   + static_cast<uint32_t>(n) * 8U; }
inline constexpr uint32_t wcidAttr(uint8_t n) { return kWcidAttrBase + static_cast<uint32_t>(n) * 4U; }

// eFuse fields
constexpr uint16_t kEeChipId            = 0x0000;
constexpr uint16_t kEeMacAddr           = 0x0004;
constexpr uint16_t kEeXtalTrim1         = 0x003A;
constexpr uint16_t kEeTxPower0Start2G   = 0x0056;
constexpr uint16_t kEeTxPower0Start5G   = 0x0062;
constexpr uint16_t kTxPowerGroupSize5G  = 5;
constexpr uint16_t kEeXtalTrim2         = 0x009E;

// Firmware loading constants
constexpr uint16_t kFwReset             = 0x0001;
constexpr uint16_t kFwLoadIvb           = 0x0012;
constexpr uint32_t kFwIlmOffset         = 0x080000;
constexpr uint32_t kFwDlmOffset         = 0x110800;
constexpr uint32_t kFwChunkSize         = 0x3800;
constexpr uint32_t kCmdHdrLen           = 4;
constexpr uint32_t kDrainLen            = 0x1000;

// DMA ports
enum DmaPort : uint8_t {
    kWlanPort  = 0,
    kCpuRxPort = 1,
    kCpuTxPort = 2,
};

// MCU commands
enum McuCmd : uint8_t {
    kCmdNone           = 0,
    kCmdFunSetOp       = 1,
    kCmdLoadCr         = 2,
    kCmdInitGainOp     = 3,   // Microsoft proprietary firmware subcommands
    kCmdBurstWrite     = 8,
    kCmdLedModeOp      = 16,
    kCmdPowerSavingOp  = 20,
    kCmdWowFeature     = 24,
    kCmdSwitchChannel  = 30,
    kCmdCalibrationOp  = 31,
};

enum McuFunction : uint32_t {
    kFuncQSelect = 1,
};

enum McuCrMode : uint8_t {
    kCrRfBbp = 2,
};

enum McuPowerMode : uint32_t {
    kRadioOff = 0x30,
    kRadioOn  = 0x31,
};

enum McuCalibration : uint32_t {
    kCalTempSensor = 2,
    kCalRxdcoc     = 3,
    kCalRc         = 4,
};

enum MsCommand : uint32_t {
    kMsSetMacAddress     = 0x00,
    kMsAddClient         = 0x01,
    kMsRemoveClient      = 0x02,
    kMsSetIdleTime       = 0x05,
    kMsSetChanCandidates = 0x07,
};

enum WowFeature : uint32_t {
    kWowEnable  = 0x01,
    kWowTraffic = 0x03,
};

enum WowTraffic : uint8_t {
    kWowToFirmware = 0x00,
    kWowToHost     = 0x01,
};

enum LedMode : uint32_t {
    kLedBlink = 0x00,
    kLedOn    = 0x01,
    kLedOff   = 0x02,
};

enum Event : uint8_t {
    kEvtCmdDone    = 0x00,
    kEvtCmdError   = 0x01,
    kEvtCmdRetry   = 0x02,
    kEvtButton     = 0x04,
    kEvtPacketRx   = 0x0C,
    kEvtClientLost = 0x0E,
};

enum ClientCmd : uint8_t {
    kClientPairReq          = 0x01,
    kClientPairResp         = 0x02,
    kClientEnableEncryption = 0x10,
};

enum PhyBandwidth : uint8_t {
    kBw20 = 0,
    kBw40 = 1,
    kBw80 = 2,
};

enum CalChannelGroup : uint8_t {
    kCh5gJapan   = 0,
    kCh5gUnii1   = 1,
    kCh5gUnii2   = 2,
    kCh5gUnii2e1 = 3,
    kCh5gUnii2e2 = 4,
    kCh5gUnii3   = 5,
};

// TXD / MCU message info bits
constexpr uint32_t kMcuMsgTypeCmd = 1U << 30;
constexpr uint32_t kTxdInfo80211  = 1U << 19;
constexpr uint32_t kTxdInfoWiv    = 1U << 24;
constexpr uint32_t kQselEdca      = 2U;

// TXWI / RXWI constants
constexpr uint16_t kTxwiFlagsTs          = 1U << 3;
constexpr uint16_t kTxwiFlagsMpduDensity4 = 5U << 5;  // IEEE80211_HT_MPDU_DENSITY_4 == 5
constexpr uint16_t kTxwiRateOfdm         = 1U << 13;  // MT_PHY_TYPE_OFDM == 1
constexpr uint8_t  kTxwiAckCtlReq        = 1U << 0;
constexpr uint8_t  kTxwiAckCtlNseq       = 1U << 1;

constexpr uint32_t kRxInfoL2Pad          = 1U << 14;
constexpr uint32_t kWcidAttrPairwise     = 1U << 0;
constexpr uint32_t kCipherAesCcmp        = 4U;

struct Channel {
    uint8_t index;
    uint8_t band;
    PhyBandwidth bandwidth;
    CalChannelGroup group;
    bool scan;
    uint8_t power;
};

struct __attribute__((packed)) FwHeader {
    uint32_t ilmLen;
    uint32_t dlmLen;
    uint16_t buildVer;
    uint16_t fwVer;
    uint8_t  pad[4];
    char     buildTime[16];
};
static_assert(sizeof(FwHeader) == 32, "mt76::FwHeader must be 32 bytes");

struct __attribute__((packed)) MsgLoadCr {
    uint8_t mode;
    uint8_t temperature;
    uint8_t channel;
    uint8_t padding;
};

struct __attribute__((packed)) MsgSwitchChannel {
    uint8_t  channel;
    uint8_t  padding1[3];
    uint16_t txRxSetting;
    uint8_t  padding2[10];
    uint8_t  bandwidth;
    uint8_t  txPower;
    uint8_t  scan;
    uint8_t  unknown;
};
static_assert(sizeof(MsgSwitchChannel) == 20, "MsgSwitchChannel must be 20 bytes");

struct __attribute__((packed)) TxWI {
    uint16_t flags;
    uint16_t rate;
    uint8_t  ackCtl;
    uint8_t  wcid;
    uint16_t lenCtl;
    uint32_t iv;
    uint32_t eiv;
    uint8_t  aid;
    uint8_t  txstream;
    uint8_t  ctl2;
    uint8_t  pktid;
};
static_assert(sizeof(TxWI) == 20, "TxWI must be 20 bytes");

struct __attribute__((packed)) RxWI {
    uint32_t rxinfo;
    uint32_t ctl;
    uint16_t tidSn;
    uint16_t rate;
    uint8_t  rssi[4];
    uint32_t bbpRxinfo[4];
};
static_assert(sizeof(RxWI) == 32, "RxWI must be 32 bytes");

struct __attribute__((packed)) Hdr3Addr {
    uint16_t frameControl;
    uint16_t durationId;
    uint8_t  addr1[6];
    uint8_t  addr2[6];
    uint8_t  addr3[6];
    uint16_t seqCtrl;
};
static_assert(sizeof(Hdr3Addr) == 24, "Hdr3Addr must be 24 bytes");

struct __attribute__((packed)) QosHdr {
    uint16_t frameControl;
    uint16_t durationId;
    uint8_t  addr1[6];
    uint8_t  addr2[6];
    uint8_t  addr3[6];
    uint16_t seqCtrl;
    uint16_t qosCtrl;
};
static_assert(sizeof(QosHdr) == 26, "QosHdr must be 26 bytes");

struct __attribute__((packed)) BeaconFixed {
    uint64_t timestamp;
    uint16_t beaconInt;
    uint16_t capabInfo;
};
static_assert(sizeof(BeaconFixed) == 12, "BeaconFixed must be 12 bytes");

struct __attribute__((packed)) AssocRespFixed {
    uint16_t capabInfo;
    uint16_t statusCode;
    uint16_t aid;
};
static_assert(sizeof(AssocRespFixed) == 6, "AssocRespFixed must be 6 bytes");

}  // namespace mt76
