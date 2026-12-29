// SPDX-License-Identifier: GPL-2.0-or-later
//
// Stage 1 + Stage 2 MT7612U bring-up, radio initialization, pairing, and client association
// ported from https://github.com/dlundqvist/xone (transport/mt76.c, transport/dongle.c).
#include <DriverKit/DriverKit.h>
#include <os/log.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <USBDriverKit/USBDriverKit.h>
#include "FirmwareData.h"
#include "GipProtocol.h"
#include "MT76Defs.h"
#include "XoneDongle.h"
#include "XonePad.h"

namespace {
constexpr uint32_t kUsbTimeoutMs   = 1000;
constexpr uint32_t kPollRetries    = 50;
constexpr uint32_t kCmdOutBufSize  = mt76::kCmdHdrLen + mt76::kFwChunkSize + 4 + mt76::kCmdHdrLen;
constexpr uint32_t kNumCmdRx       = 4;
constexpr uint32_t kNumWlanRx      = 4;
constexpr uint32_t kMaxRespMisses  = 3;
constexpr uint64_t kPairingMs      = 60000;
constexpr uint64_t kPairScanMs     = 2000;
constexpr uint64_t kAssocSettleMs  = 1000;

constexpr uint8_t kReqTypeVendorIn  = 0xC0;
constexpr uint8_t kReqTypeVendorOut = 0x40;

constexpr mt76::Channel kDefaultChannels[mt76::kNumChannels] = {
    {0x01, 0x01, mt76::kBw20, mt76::kCh5gJapan, true,  0},
    {0x06, 0x02, mt76::kBw20, mt76::kCh5gJapan, true,  0},
    {0x0B, 0x03, mt76::kBw20, mt76::kCh5gJapan, true,  0},
    {0x24, 0x01, mt76::kBw40, mt76::kCh5gUnii1, true,  0},
    {0x28, 0x01, mt76::kBw40, mt76::kCh5gUnii1, false, 0},
    {0x2C, 0x02, mt76::kBw40, mt76::kCh5gUnii1, true,  0},
    {0x30, 0x02, mt76::kBw40, mt76::kCh5gUnii1, false, 0},
    {0x95, 0x01, mt76::kBw80, mt76::kCh5gUnii3, true,  0},
    {0x99, 0x01, mt76::kBw80, mt76::kCh5gUnii3, false, 0},
    {0x9D, 0x02, mt76::kBw80, mt76::kCh5gUnii3, true,  0},
    {0xA1, 0x02, mt76::kBw80, mt76::kCh5gUnii3, false, 0},
    {0xA5, 0x02, mt76::kBw80, mt76::kCh5gUnii3, false, 0},
};

struct MacAddr {
    uint8_t b[6];
};

struct RxSlotContext {
    uint32_t index;
};

struct GipRxBuf {
    uint8_t wcid;
    uint32_t len;
    uint64_t ts;
    uint8_t data[128];
};

struct ClientSlot {
    bool active;
    bool announced;
    bool gotInput;
    bool guideDown;
    uint8_t wcid;  // 1..16
    uint8_t gipSeq;
    uint8_t addr[6];
    uint64_t associatedAtMs;
    gip::InputPacket lastInput;
    XonePad *pad;
    IOBufferMemoryDescriptor *reportBuf;
    uint8_t *reportBytes;
};

uint64_t nowMs() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}

bool isValidUnicastMac(const uint8_t mac[6]) {
    if (mac[0] & 0x01) return false;  // multicast/broadcast
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0) return true;
    }
    return false;
}

uint32_t get80211HdrLen(const uint8_t *data, uint32_t len) {
    if (len < 2) return 0;
    uint16_t fc = static_cast<uint16_t>(data[0] | (data[1] << 8));
    uint16_t ftype = fc & mt76::kFcFtypeMask;
    uint16_t stype = fc & mt76::kFcStypeMask;
    if (ftype == mt76::kFcFtypeMgmt) return 24;
    if (ftype == mt76::kFcFtypeData) {
        uint32_t hdrLen = 24;
        if ((fc & 0x0300U) == 0x0300U) hdrLen += 6;  // ToDS + FromDS -> 4-addr
        if (stype & 0x0080U) {
            hdrLen += 2;                             // QoS control
            if (fc & 0x8000U) hdrLen += 4;           // HT control
        }
        return hdrLen;
    }
    return 0;
}
}  // namespace

struct XoneDongle_IVars {
    IODispatchQueue *workQueue;
    IOUSBHostInterface *interface;
    IOUSBHostPipe *outPipe;
    IOUSBHostPipe *inWlanPipe;
    IOUSBHostPipe *inCmdPipe;

    // Synchronous control / bulk-out / drain buffers (used exclusively on workQueue)
    IOBufferMemoryDescriptor *ctrlBuf;
    IOBufferMemoryDescriptor *outBuf;
    IOBufferMemoryDescriptor *drainBuf;
    uint32_t *ctrlWord;
    uint8_t *outBytes;

    // Async RX pools (completions run on default queue, separate from workQueue)
    IOBufferMemoryDescriptor *cmdRxBuf[kNumCmdRx];
    uint8_t *cmdRxBytes[kNumCmdRx];
    OSAction *cmdRxAction[kNumCmdRx];

    IOBufferMemoryDescriptor *wlanRxBuf[kNumWlanRx];
    uint8_t *wlanRxBytes[kNumWlanRx];
    OSAction *wlanRxAction[kNumWlanRx];

    // Pairing timeout & channel scan timer on workQueue
    IOTimerDispatchSource *pairTimer;
    OSAction *pairAction;

    uint16_t productID;
    uint32_t asicVersion;
    uint8_t mac[6];

    // Radio & channel state (workQueue)
    mt76::Channel channels[mt76::kNumChannels];
    uint32_t channelIdx;
    bool radioReady;
    bool pairing;
    uint32_t pairingScanIdx;
    uint64_t pairingDeadlineMs;
    _Atomic uint64_t lastWlanRxMs;
    _Atomic uint64_t assocIgnoreUntilMs;

    // MCU command response handshake (RX queue writes lastResp, workQueue reads)
    _Atomic bool waitResp;
    _Atomic uint32_t lastResp;
    uint8_t lastSeq;
    uint8_t respMisses;

    // Associated wireless clients (workQueue)
    ClientSlot clients[mt76::kMaxClients];
    uint32_t clientCount;
    char pendingSerial[24];

    char statusText[128];
    char lastEventText[128];
    _Atomic bool stopping;
};

bool XoneDongle::init() {
    if (!super::init()) return false;
    ivars = IONewZero(XoneDongle_IVars, 1);
    return ivars != nullptr;
}

void XoneDongle::free() {
    if (ivars) {
        for (uint32_t i = 0; i < mt76::kMaxClients; i++) {
            OSSafeReleaseNULL(ivars->clients[i].pad);
            OSSafeReleaseNULL(ivars->clients[i].reportBuf);
            ivars->clients[i].reportBytes = nullptr;
        }
        OSSafeReleaseNULL(ivars->pairTimer);
        OSSafeReleaseNULL(ivars->pairAction);
        for (uint32_t i = 0; i < kNumCmdRx; i++) {
            OSSafeReleaseNULL(ivars->cmdRxAction[i]);
            OSSafeReleaseNULL(ivars->cmdRxBuf[i]);
            ivars->cmdRxBytes[i] = nullptr;
        }
        for (uint32_t i = 0; i < kNumWlanRx; i++) {
            OSSafeReleaseNULL(ivars->wlanRxAction[i]);
            OSSafeReleaseNULL(ivars->wlanRxBuf[i]);
            ivars->wlanRxBytes[i] = nullptr;
        }
        OSSafeReleaseNULL(ivars->drainBuf);
        OSSafeReleaseNULL(ivars->outBuf);
        OSSafeReleaseNULL(ivars->ctrlBuf);
        OSSafeReleaseNULL(ivars->inCmdPipe);
        OSSafeReleaseNULL(ivars->inWlanPipe);
        OSSafeReleaseNULL(ivars->outPipe);
        OSSafeReleaseNULL(ivars->interface);
        OSSafeReleaseNULL(ivars->workQueue);
        ivars->ctrlWord = nullptr;
        ivars->outBytes = nullptr;
        IOSafeDeleteNULL(ivars, XoneDongle_IVars, 1);
    }
    super::free();
}

void XoneDongle::PublishStatus(const char *status, const char *lastEvent) {
    if (status) {
        strlcpy(ivars->statusText, status, sizeof(ivars->statusText));
    }
    if (lastEvent) {
        strlcpy(ivars->lastEventText, lastEvent, sizeof(ivars->lastEventText));
    }
    auto dict = OSDictionary::withCapacity(8);
    if (!dict) return;
    OSDictionarySetStringValue(dict, "XoneStatus", ivars->statusText);
    OSDictionarySetStringValue(dict, "XoneLastEvent", ivars->lastEventText);
    OSDictionarySetUInt64Value(dict, "XoneASIC", ivars->asicVersion);
    char macStr[24] = {};
    snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x", ivars->mac[0],
             ivars->mac[1], ivars->mac[2], ivars->mac[3], ivars->mac[4], ivars->mac[5]);
    OSDictionarySetStringValue(dict, "XoneMAC", macStr);
    uint8_t chan = ivars->radioReady ? ivars->channels[ivars->channelIdx].index : 0;
    OSDictionarySetUInt64Value(dict, "XoneChannel", chan);
    OSDictionarySetValue(dict, "XonePairing", ivars->pairing ? kOSBooleanTrue : kOSBooleanFalse);
    OSDictionarySetUInt64Value(dict, "XoneClients", ivars->clientCount);
    SetProperties(dict);
    OSSafeReleaseNULL(dict);
}

kern_return_t IMPL(XoneDongle, Start) {
    auto interface = OSDynamicCast(IOUSBHostInterface, provider);
    if (!interface) return kIOReturnBadArgument;

    kern_return_t ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) return ret;

    ret = OpenPipes(interface);
    if (ret != kIOReturnSuccess) {
        if (ivars->interface) {
            ivars->interface->Close(this, 0);
            OSSafeReleaseNULL(ivars->interface);
        }
        Stop(provider, SUPERDISPATCH);
        return ret;
    }

    PublishStatus("Starting MT7612U bring-up...", "USB interface opened");
    RegisterService();

    this->retain();
    ivars->workQueue->DispatchAsync(^{
        BringUp();
        this->release();
    });
    return kIOReturnSuccess;
}

kern_return_t IMPL(XoneDongle, Stop) {
    if (__c11_atomic_exchange(&ivars->stopping, true, __ATOMIC_ACQ_REL)) {
        return kIOReturnSuccess;
    }
    PublishStatus("Stopping", nullptr);

    for (uint32_t i = 0; i < mt76::kMaxClients; i++) {
        if (ivars->clients[i].pad) {
            ivars->clients[i].pad->Terminate(0);
            OSSafeReleaseNULL(ivars->clients[i].pad);
        }
        OSSafeReleaseNULL(ivars->clients[i].reportBuf);
        ivars->clients[i].reportBytes = nullptr;
        ivars->clients[i].active = false;
    }

    if (ivars->outPipe) ivars->outPipe->Abort(0, kIOReturnAborted, nullptr);
    if (ivars->inWlanPipe) ivars->inWlanPipe->Abort(0, kIOReturnAborted, nullptr);
    if (ivars->inCmdPipe) ivars->inCmdPipe->Abort(0, kIOReturnAborted, nullptr);

    __block _Atomic uint32_t waiting = 1;
    if (provider) provider->retain();
    this->retain();
    void (^finish)(void) = ^{
        if (__c11_atomic_fetch_sub(&waiting, 1U, __ATOMIC_ACQ_REL) > 1) return;
        for (uint32_t i = 0; i < mt76::kMaxClients; i++) {
            OSSafeReleaseNULL(ivars->clients[i].pad);
            OSSafeReleaseNULL(ivars->clients[i].reportBuf);
            ivars->clients[i].reportBytes = nullptr;
        }
        OSSafeReleaseNULL(ivars->pairTimer);
        OSSafeReleaseNULL(ivars->pairAction);
        for (uint32_t i = 0; i < kNumCmdRx; i++) OSSafeReleaseNULL(ivars->cmdRxAction[i]);
        for (uint32_t i = 0; i < kNumWlanRx; i++) OSSafeReleaseNULL(ivars->wlanRxAction[i]);
        if (ivars->interface) {
            ivars->interface->Close(this, 0);
            OSSafeReleaseNULL(ivars->interface);
        }
        Stop(provider, SUPERDISPATCH);
        if (provider) provider->release();
        this->release();
    };

    if (ivars->pairTimer) {
        __c11_atomic_fetch_add(&waiting, 1U, __ATOMIC_ACQ_REL);
        if (ivars->pairTimer->Cancel(finish) != kIOReturnSuccess) finish();
    }
    if (ivars->pairAction) {
        __c11_atomic_fetch_add(&waiting, 1U, __ATOMIC_ACQ_REL);
        if (ivars->pairAction->Cancel(finish) != kIOReturnSuccess) finish();
    }
    for (uint32_t i = 0; i < kNumCmdRx; i++) {
        if (ivars->cmdRxAction[i]) {
            __c11_atomic_fetch_add(&waiting, 1U, __ATOMIC_ACQ_REL);
            if (ivars->cmdRxAction[i]->Cancel(finish) != kIOReturnSuccess) finish();
        }
    }
    for (uint32_t i = 0; i < kNumWlanRx; i++) {
        if (ivars->wlanRxAction[i]) {
            __c11_atomic_fetch_add(&waiting, 1U, __ATOMIC_ACQ_REL);
            if (ivars->wlanRxAction[i]->Cancel(finish) != kIOReturnSuccess) finish();
        }
    }
    finish();
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::OpenPipes(IOUSBHostInterface *interface) {
    kern_return_t ret =
        IODispatchQueue::Create("com.bearcove.xone-macos.work", 0, 0, &ivars->workQueue);
    if (ret != kIOReturnSuccess) return ret;

    ret = interface->Open(this, 0, nullptr);
    if (ret != kIOReturnSuccess) return ret;
    interface->retain();
    ivars->interface = interface;

    IOUSBHostDevice *device = nullptr;
    if (interface->CopyDevice(&device) == kIOReturnSuccess && device) {
        if (auto devDesc = device->CopyDeviceDescriptor()) {
            ivars->productID = devDesc->idProduct;
            IOUSBHostFreeDescriptor(devDesc);
        }
        OSSafeReleaseNULL(device);
    }

    ret = interface->CopyPipe(mt76::kEpOut, &ivars->outPipe);
    if (ret != kIOReturnSuccess || !ivars->outPipe) return kIOReturnNotFound;
    ret = interface->CopyPipe(mt76::kEpInWlan, &ivars->inWlanPipe);
    if (ret != kIOReturnSuccess || !ivars->inWlanPipe) return kIOReturnNotFound;
    ret = interface->CopyPipe(mt76::kEpInCmd, &ivars->inCmdPipe);
    if (ret != kIOReturnSuccess || !ivars->inCmdPipe) return kIOReturnNotFound;

    auto allocBuf = [&](uint32_t size, IOBufferMemoryDescriptor **buf, uint8_t **ptr) -> kern_return_t {
        kern_return_t r = interface->CreateIOBuffer(kIOMemoryDirectionInOut, size, buf);
        if (r != kIOReturnSuccess) return r;
        IOAddressSegment seg = {};
        r = (*buf)->GetAddressRange(&seg);
        if (r != kIOReturnSuccess || seg.address == 0 || seg.length < size) {
            return r != kIOReturnSuccess ? r : kIOReturnNoMemory;
        }
        if (ptr) *ptr = reinterpret_cast<uint8_t *>(seg.address);
        return kIOReturnSuccess;
    };

    uint8_t *ctrlPtr = nullptr;
    ret = allocBuf(sizeof(uint32_t), &ivars->ctrlBuf, &ctrlPtr);
    if (ret != kIOReturnSuccess) return ret;
    ivars->ctrlWord = reinterpret_cast<uint32_t *>(ctrlPtr);

    ret = allocBuf(kCmdOutBufSize, &ivars->outBuf, &ivars->outBytes);
    if (ret != kIOReturnSuccess) return ret;

    ret = allocBuf(mt76::kDrainLen, &ivars->drainBuf, nullptr);
    if (ret != kIOReturnSuccess) return ret;

    for (uint32_t i = 0; i < kNumCmdRx; i++) {
        ret = allocBuf(mt76::kLenCmdPkt, &ivars->cmdRxBuf[i], &ivars->cmdRxBytes[i]);
        if (ret != kIOReturnSuccess) return ret;
        ret = CreateActionCmdReadDone(sizeof(RxSlotContext), &ivars->cmdRxAction[i]);
        if (ret != kIOReturnSuccess) return ret;
        static_cast<RxSlotContext *>(ivars->cmdRxAction[i]->GetReference())->index = i;
    }

    for (uint32_t i = 0; i < kNumWlanRx; i++) {
        ret = allocBuf(mt76::kLenWlanPkt, &ivars->wlanRxBuf[i], &ivars->wlanRxBytes[i]);
        if (ret != kIOReturnSuccess) return ret;
        ret = CreateActionWlanReadDone(sizeof(RxSlotContext), &ivars->wlanRxAction[i]);
        if (ret != kIOReturnSuccess) return ret;
        static_cast<RxSlotContext *>(ivars->wlanRxAction[i]->GetReference())->index = i;
    }

    ret = IOTimerDispatchSource::Create(ivars->workQueue, &ivars->pairTimer);
    if (ret != kIOReturnSuccess) return ret;
    ret = CreateActionPairTick(0, &ivars->pairAction);
    if (ret != kIOReturnSuccess) return ret;
    ret = ivars->pairTimer->SetHandler(ivars->pairAction);
    if (ret != kIOReturnSuccess) return ret;
    return ivars->pairTimer->SetEnable(false);
}

// MARK: - MT7612U Register & eFuse I/O

kern_return_t XoneDongle::ReadReg(uint32_t addr, uint32_t *val) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
    uint8_t req = mt76::kVendMultiRead;
    if (addr & mt76::kVendTypeCfg) {
        req = mt76::kVendReadCfg;
        addr &= ~mt76::kVendTypeCfg;
    }
    uint16_t transferred = 0;
    kern_return_t ret = ivars->interface->DeviceRequest(
        kReqTypeVendorIn, req, static_cast<uint16_t>(addr >> 16),
        static_cast<uint16_t>(addr & 0xFFFFU), sizeof(uint32_t), ivars->ctrlBuf, &transferred,
        kUsbTimeoutMs);
    if (ret != kIOReturnSuccess) return ret;
    if (transferred != sizeof(uint32_t)) return kIOReturnUnderrun;
    *val = *ivars->ctrlWord;
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::WriteReg(uint32_t addr, uint32_t val) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
    uint8_t req = mt76::kVendMultiWrite;
    if (addr & mt76::kVendTypeCfg) {
        req = mt76::kVendWriteCfg;
        addr &= ~mt76::kVendTypeCfg;
    }
    *ivars->ctrlWord = val;
    uint16_t transferred = 0;
    kern_return_t ret = ivars->interface->DeviceRequest(
        kReqTypeVendorOut, req, static_cast<uint16_t>(addr >> 16),
        static_cast<uint16_t>(addr & 0xFFFFU), sizeof(uint32_t), ivars->ctrlBuf, &transferred,
        kUsbTimeoutMs);
    if (ret != kIOReturnSuccess) return ret;
    return transferred == sizeof(uint32_t) ? kIOReturnSuccess : kIOReturnUnderrun;
}

kern_return_t XoneDongle::PollReg(uint32_t addr, uint32_t mask, uint32_t expected) {
    uint64_t deadline = nowMs() + 2000;
    kern_return_t lastErr = kIOReturnTimeout;
    for (uint32_t i = 0; i < kPollRetries; i++) {
        if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        uint32_t reg = 0;
        lastErr = ReadReg(addr, &reg);
        if (lastErr == kIOReturnSuccess && (reg & mask) == expected) return kIOReturnSuccess;
        if (lastErr == kIOReturnNoDevice || lastErr == kIOReturnAborted) return lastErr;
        if (lastErr != kIOReturnSuccess && nowMs() >= deadline) return lastErr;
        IOSleep(15);
    }
    return lastErr != kIOReturnSuccess ? lastErr : kIOReturnTimeout;
}

kern_return_t XoneDongle::ReadEfuse(uint16_t addr, uint8_t *out, uint32_t len) {
    uint32_t ctrl = 0;
    kern_return_t ret = ReadReg(mt76::kEfuseCtrl, &ctrl);
    if (ret != kIOReturnSuccess) return ret;

    ctrl &= ~(mt76::kEfuseCtrlAinMask | mt76::kEfuseCtrlModeMask);
    ctrl |= mt76::kEfuseCtrlKick;
    ctrl |= (static_cast<uint32_t>(addr & ~0x0FU) << 16) & mt76::kEfuseCtrlAinMask;

    ret = WriteReg(mt76::kEfuseCtrl, ctrl);
    if (ret != kIOReturnSuccess) return ret;
    ret = PollReg(mt76::kEfuseCtrl, mt76::kEfuseCtrlKick, 0);
    if (ret != kIOReturnSuccess) return ret;

    for (uint32_t i = 0; i < len; i += sizeof(uint32_t)) {
        uint32_t offset = (addr & 0x0CU) + i;
        uint32_t val = 0;
        ret = ReadReg(mt76::kEfuseDataBase + offset, &val);
        if (ret != kIOReturnSuccess) return ret;
        uint32_t remaining = (len - i) < sizeof(uint32_t) ? (len - i) : sizeof(uint32_t);
        memcpy(out + i, &val, remaining);
    }
    return kIOReturnSuccess;
}

// MARK: - Bulk OUT & MCU Commands

kern_return_t XoneDongle::SendBulkOut(const uint8_t *data, uint32_t len) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
    if (len > kCmdOutBufSize) return kIOReturnBadArgument;
    if (data != ivars->outBytes) {
        memcpy(ivars->outBytes, data, len);
    }
    uint32_t transferred = 0;
    return ivars->outPipe->IO(ivars->outBuf, len, &transferred, kUsbTimeoutMs);
}

kern_return_t XoneDongle::SendCommand(uint8_t cmd, const void *payload, uint32_t payloadLen,
                                      bool waitResp) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
    uint32_t paddedLen = (payloadLen + 3U) & ~3U;
    uint32_t totalLen = mt76::kCmdHdrLen + paddedLen + mt76::kCmdHdrLen;
    if (totalLen > kCmdOutBufSize) return kIOReturnBadArgument;

    uint8_t seq = 0;
    if (waitResp && cmd != 0 && __c11_atomic_load(&ivars->waitResp, __ATOMIC_ACQUIRE)) {
        seq = static_cast<uint8_t>((ivars->lastSeq % 15U) + 1U);
        ivars->lastSeq = seq;
        __c11_atomic_store(&ivars->lastResp, 0U, __ATOMIC_RELEASE);
    }

    uint32_t info = mt76::kMcuMsgTypeCmd | (static_cast<uint32_t>(mt76::kCpuTxPort) << 27) |
                    (static_cast<uint32_t>(cmd) << 20) | (static_cast<uint32_t>(seq) << 16) |
                    (paddedLen & 0xFFFFU);
    memcpy(ivars->outBytes, &info, sizeof(info));
    if (payload && payloadLen > 0) {
        memcpy(ivars->outBytes + mt76::kCmdHdrLen, payload, payloadLen);
    }
    memset(ivars->outBytes + mt76::kCmdHdrLen + payloadLen, 0,
           (paddedLen - payloadLen) + mt76::kCmdHdrLen);

    kern_return_t ret = SendBulkOut(ivars->outBytes, totalLen);
    if (ret != kIOReturnSuccess || seq == 0) return ret;

    uint64_t deadline = nowMs() + kUsbTimeoutMs;
    while (nowMs() < deadline) {
        if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        uint32_t resp = __c11_atomic_load(&ivars->lastResp, __ATOMIC_ACQUIRE);
        if ((resp & 0xFFU) == seq) {
            ivars->respMisses = 0;
            return kIOReturnSuccess;
        }
        IOSleep(2);
    }

    if (++ivars->respMisses >= kMaxRespMisses) {
        __c11_atomic_store(&ivars->waitResp, false, __ATOMIC_RELEASE);
    }
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::SendWlan(const void *frame, uint32_t frameLen) {
    uint32_t bodyLen = sizeof(mt76::TxWI) + frameLen;
    uint32_t paddedLen = (bodyLen + 3U) & ~3U;
    uint32_t totalLen = mt76::kCmdHdrLen + paddedLen + mt76::kCmdHdrLen;
    if (totalLen > kCmdOutBufSize) return kIOReturnBadArgument;

    uint32_t info = (static_cast<uint32_t>(mt76::kWlanPort) << 27) |
                    (mt76::kQselEdca << 25) | mt76::kTxdInfoWiv | mt76::kTxdInfo80211 |
                    (paddedLen & 0xFFFFU);
    mt76::TxWI txwi = {};
    txwi.flags = mt76::kTxwiFlagsMpduDensity4;
    txwi.rate = mt76::kTxwiRateOfdm;
    txwi.ackCtl = mt76::kTxwiAckCtlReq;
    txwi.wcid = 0xFF;
    txwi.lenCtl = static_cast<uint16_t>(frameLen);

    memcpy(ivars->outBytes, &info, sizeof(info));
    memcpy(ivars->outBytes + mt76::kCmdHdrLen, &txwi, sizeof(txwi));
    memcpy(ivars->outBytes + mt76::kCmdHdrLen + sizeof(txwi), frame, frameLen);
    memset(ivars->outBytes + mt76::kCmdHdrLen + bodyLen, 0,
           (paddedLen - bodyLen) + mt76::kCmdHdrLen);
    return SendBulkOut(ivars->outBytes, totalLen);
}

kern_return_t XoneDongle::WriteBurst(uint32_t regOffset, const void *data, uint32_t len) {
    uint8_t buf[256];
    if (sizeof(uint32_t) + len > sizeof(buf)) return kIOReturnBadArgument;
    uint32_t mapped = regOffset + mt76::kMcuMemmapWlan;
    memcpy(buf, &mapped, sizeof(mapped));
    memcpy(buf + sizeof(mapped), data, len);
    return SendCommand(mt76::kCmdBurstWrite, buf, sizeof(mapped) + len, true);
}

kern_return_t XoneDongle::SendMsCommand(uint32_t msCmd, const void *data, uint32_t len) {
    uint8_t buf[256];
    if (sizeof(uint32_t) + len > sizeof(buf)) return kIOReturnBadArgument;
    memcpy(buf, &msCmd, sizeof(msCmd));
    if (data && len > 0) memcpy(buf + sizeof(msCmd), data, len);
    return SendCommand(mt76::kCmdInitGainOp, buf, sizeof(msCmd) + len, true);
}

kern_return_t XoneDongle::SetLedMode(uint32_t mode) {
    return SendCommand(mt76::kCmdLedModeOp, &mode, sizeof(mode), true);
}

kern_return_t XoneDongle::SetPowerMode(uint32_t mode) {
    return SendCommand(mt76::kCmdPowerSavingOp, &mode, sizeof(mode), true);
}

kern_return_t XoneDongle::LoadCr(uint8_t mode) {
    mt76::MsgLoadCr msg = {};
    msg.mode = mode;
    return SendCommand(mt76::kCmdLoadCr, &msg, sizeof(msg), true);
}

kern_return_t XoneDongle::Calibrate(uint32_t cal, uint32_t val) {
    uint32_t args[2] = {cal, val};
    return SendCommand(mt76::kCmdCalibrationOp, args, sizeof(args), true);
}

kern_return_t XoneDongle::SwitchChannel(uint32_t chanIdx) {
    const mt76::Channel &chan = ivars->channels[chanIdx];
    mt76::MsgSwitchChannel msg = {};
    msg.channel = chan.index;
    msg.txRxSetting = 0x0101;
    msg.bandwidth = chan.bandwidth;
    msg.txPower = chan.power;
    msg.scan = chan.scan ? 1 : 0;
    return SendCommand(mt76::kCmdSwitchChannel, &msg, sizeof(msg), true);
}

kern_return_t XoneDongle::SetWowTraffic(uint8_t traffic) {
    uint8_t buf[5];
    uint32_t feat = mt76::kWowTraffic;
    memcpy(buf, &feat, sizeof(feat));
    buf[4] = traffic;
    return SendCommand(mt76::kCmdWowFeature, buf, sizeof(buf), true);
}

kern_return_t XoneDongle::SetWowEnable(bool enable) {
    uint8_t buf[6];
    uint32_t feat = mt76::kWowEnable;
    memcpy(buf, &feat, sizeof(feat));
    buf[4] = enable ? 1 : 0;
    buf[5] = ivars->channels[ivars->channelIdx].index;
    return SendCommand(mt76::kCmdWowFeature, buf, sizeof(buf), true);
}

// MARK: - Firmware Upload & MCU Boot

kern_return_t XoneDongle::Quiesce() {
    kern_return_t ret = WriteReg(mt76::kMacSysCtrl, 0);
    if (ret != kIOReturnSuccess) return ret;
    IOSleep(20);

    IOUSBHostPipe *pipes[] = {ivars->inWlanPipe, ivars->inCmdPipe};
    for (IOUSBHostPipe *pipe : pipes) {
        uint64_t end = nowMs() + 250;
        while (nowMs() < end) {
            if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
            uint32_t got = 0;
            if (pipe->IO(ivars->drainBuf, mt76::kDrainLen, &got, 20) != kIOReturnSuccess) break;
        }
    }
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::ResetFirmware() {
    uint16_t transferred = 0;
    kern_return_t ret = ivars->interface->DeviceRequest(
        kReqTypeVendorOut, mt76::kVendDevMode, mt76::kFwReset, 0, 0, nullptr, &transferred,
        kUsbTimeoutMs);
    if (ret != kIOReturnSuccess) return ret;

    IOSleep(10);
    for (uint32_t i = 0; i < kPollRetries; i++) {
        if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        uint32_t val = 0;
        ret = ReadReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, &val);
        if (ret != kIOReturnSuccess) return ret;
        if ((val & 1U) == 0) return kIOReturnSuccess;
        IOSleep(15);
    }
    return kIOReturnTimeout;
}

kern_return_t XoneDongle::SendFirmwarePart(uint32_t offset, const uint8_t *data, uint32_t len) {
    for (uint32_t pos = 0; pos < len; pos += mt76::kFwChunkSize) {
        if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        uint32_t dataLen = (len - pos) < mt76::kFwChunkSize ? (len - pos) : mt76::kFwChunkSize;
        uint32_t chunkLen = (dataLen + 3U) & ~3U;

        kern_return_t ret = WriteReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, offset + pos);
        if (ret != kIOReturnSuccess) return ret;
        ret = WriteReg(mt76::kFceDmaLen | mt76::kVendTypeCfg, chunkLen << 16);
        if (ret != kIOReturnSuccess) return ret;

        ret = SendCommand(mt76::kCmdNone, data + pos, dataLen, false);
        if (ret != kIOReturnSuccess) return ret;

        uint32_t complete = 0xC0000000U | (chunkLen << 16);
        ret = PollReg(mt76::kFceDmaLen | mt76::kVendTypeCfg, 0xFFFFFFFFU, complete);
        if (ret != kIOReturnSuccess) return ret;
    }
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::WaitKeepalive(uint32_t ms) {
    uint64_t end = nowMs() + ms;
    while (nowMs() < end) {
        if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
        uint32_t val = 0;
        ReadReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, &val);
        IOSleep(15);
    }
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::LoadFirmware(const uint8_t *fwData, uint32_t fwSize) {
    if (fwSize < sizeof(mt76::FwHeader)) return kIOReturnBadArgument;
    const auto *hdr = reinterpret_cast<const mt76::FwHeader *>(fwData);
    uint32_t ilmLen = hdr->ilmLen;
    uint32_t dlmLen = hdr->dlmLen;
    if (static_cast<uint64_t>(sizeof(mt76::FwHeader)) + ilmLen + dlmLen != fwSize) {
        return kIOReturnBadArgument;
    }

    uint32_t dmaAddr = 0;
    kern_return_t ret = ReadReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, &dmaAddr);
    if (ret != kIOReturnSuccess) return ret;

    if (dmaAddr != 0) {
        ret = Quiesce();
        if (ret != kIOReturnSuccess) return ret;
        ret = ResetFirmware();
        if (ret != kIOReturnSuccess) return ret;
    }

    static const struct { uint32_t addr; uint32_t val; } kSetup[] = {
        {mt76::kUsbU3DmaCfg | mt76::kVendTypeCfg,
         mt76::kUsbDmaCfgTxBulkEn | mt76::kUsbDmaCfgRxBulkEn},
        {mt76::kFcePseCtrl, 0x01},
        {mt76::kTxCpuFromFceBasePtr, 0x00400230},
        {mt76::kTxCpuFromFceMaxCount, 0x01},
        {mt76::kTxCpuFromFceCpuIdx, 0x01},
        {mt76::kFcePdmaGlobalConf, 0x44},
        {mt76::kFceSkipFs, 0x03},
    };
    for (const auto &entry : kSetup) {
        ret = WriteReg(entry.addr, entry.val);
        if (ret != kIOReturnSuccess) return ret;
    }

    ret = SendFirmwarePart(mt76::kFwIlmOffset, fwData + sizeof(mt76::FwHeader), ilmLen);
    if (ret != kIOReturnSuccess) return ret;
    ret = SendFirmwarePart(mt76::kFwDlmOffset, fwData + sizeof(mt76::FwHeader) + ilmLen, dlmLen);
    if (ret != kIOReturnSuccess) return ret;

    ret = WriteReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, 0);
    if (ret != kIOReturnSuccess) return ret;

    uint32_t rfPatch = 0;
    ret = ReadReg(mt76::kRfPatch | mt76::kVendTypeCfg, &rfPatch);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kRfPatch | mt76::kVendTypeCfg, rfPatch & ~(1U << 19));
    if (ret != kIOReturnSuccess) return ret;

    uint16_t transferred = 0;
    ret = ivars->interface->DeviceRequest(
        kReqTypeVendorOut, mt76::kVendDevMode, mt76::kFwLoadIvb, 0, 0, nullptr, &transferred,
        kUsbTimeoutMs);
    if (ret != kIOReturnSuccess) return ret;

    ret = WaitKeepalive(500);
    if (ret != kIOReturnSuccess) return ret;
    return PollReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, 0x01, 0x01);
}

// MARK: - MT7612U Radio Initialization (ported from xone transport/mt76.c)

kern_return_t XoneDongle::ClearRange(uint32_t start, uint32_t len) {
    uint8_t zero[32] = {};
    while (len > 0) {
        uint32_t n = len < sizeof(zero) ? len : static_cast<uint32_t>(sizeof(zero));
        kern_return_t ret = WriteBurst(start, zero, n);
        if (ret != kIOReturnSuccess) return ret;
        start += n;
        len -= n;
    }
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::ClearKeys() {
    for (uint8_t i = 0; i < mt76::kNumWcid; i++) {
        kern_return_t ret = ClearRange(mt76::wcidAttr(i), 4);
        if (ret != kIOReturnSuccess) return ret;
        ret = ClearRange(mt76::wcidIv(i), 8);
        if (ret != kIOReturnSuccess) return ret;
        ret = ClearRange(mt76::wcidKey(i), 32);
        if (ret != kIOReturnSuccess) return ret;
    }
    kern_return_t ret = ClearRange(mt76::kSkeyBase0, 8 * 4 * 32);
    if (ret != kIOReturnSuccess) return ret;
    ret = ClearRange(mt76::kSkeyBase1, 8 * 4 * 32);
    if (ret != kIOReturnSuccess) return ret;
    ret = ClearRange(mt76::kSkeyModeBase0, 4 * 4);
    if (ret != kIOReturnSuccess) return ret;
    return ClearRange(mt76::kSkeyModeBase1, 4 * 4);
}

kern_return_t XoneDongle::InitRegisters() {
    static const struct { uint32_t addr; uint32_t val; } kRegs[] = {
        {mt76::kMacSysCtrl, mt76::kMacSysCtrlResetBbp | mt76::kMacSysCtrlResetCsr},
        {mt76::kUsbDmaCfg, 0},
        {mt76::kMacSysCtrl, 0},
        {mt76::kPwrPinCfg, 0},
        {mt76::kLdoCtrl1, 0x6b006464},
        {mt76::kWpdmaGloCfg, 0x70},
        {mt76::kWmmAifsn, 0x2273},
        {mt76::kWmmCwmin, 0x2344},
        {mt76::kWmmCwmax, 0x34aa},
        {mt76::kFceDmaAddr, 0x041200},
        {mt76::kTsoCtrl, 0},
        {mt76::kPbfSysCtrl, 0x080c00},
        {mt76::kPbfTxMaxPcnt, 0x1fbf1f1f},
        {mt76::kFcePseCtrl, 0x01},
        {mt76::kMacSysCtrl, mt76::kMacSysCtrlEnableRx | mt76::kMacSysCtrlEnableTx},
        {mt76::kAutoRspCfg, 0x13},
        {mt76::kMaxLenCfg, 0x3e3fff},
        {mt76::kAmpduMaxLen20M1S, 0xfffc9855},
        {mt76::kAmpduMaxLen20M2S, 0xff},
        {mt76::kBkoffSlotCfg, 0x0109},
        {mt76::kPwrPinCfg, 0},
        {mt76::kEdcaCfgBase + 0, 0x064320},
        {mt76::kEdcaCfgBase + 4, 0x0a4700},
        {mt76::kEdcaCfgBase + 8, 0x043238},
        {mt76::kEdcaCfgBase + 12, 0x03212f},
        {mt76::kTxPinCfg, 0x150f0f},
        {mt76::kTxSwCfg0, 0x101001},
        {mt76::kTxSwCfg1, 0x010000},
        {mt76::kTxopCtrlCfg, 0x10583f},
        {mt76::kTxTimeoutCfg, 0x0a0f90},
        {mt76::kTxRetryCfg, 0x47d01f0f},
        {mt76::kCckProtCfg, 0x03f40003},
        {mt76::kOfdmProtCfg, 0x03f40003},
        {mt76::kMm20ProtCfg, 0x01742004},
        {mt76::kGf20ProtCfg, 0x01742004},
        {mt76::kGf40ProtCfg, 0x03f42084},
        {mt76::kExpAckTime, 0x2c00dc},
        {mt76::kTxAlcCfg2, 0x22160a00},
        {mt76::kTxAlcCfg3, 0x22160a76},
        {mt76::kTxAlcCfg0, 0x3f3f1818},
        {mt76::kTxAlcCfg4, 0x0606},
        {mt76::kPifsTxCfg, 0x060fff},
        {mt76::kRxFiltrCfg, 0x017f17},
        {mt76::kLegacyBasicRate, 0x017f},
        {mt76::kHtBasicRate, 0x8003},
        {mt76::kPnPadMode, 0x02},
        {mt76::kTxopHldrEt, 0x02},
        {mt76::kTxProtCfg6, 0xe3f42004},
        {mt76::kTxProtCfg7, 0xe3f42084},
        {mt76::kTxProtCfg8, 0xe3f42104},
        {mt76::kDacclkEnDlyCfg, 0},
        {mt76::kRfPaModeAdj0, 0xee000000},
        {mt76::kRfPaModeAdj1, 0xee000000},
        {mt76::kTx0RfGainCorr, 0x0f3c3c3c},
        {mt76::kTx1RfGainCorr, 0x0f3c3c3c},
        {mt76::kPbfCfg, 0x1efebcf5},
        {mt76::kPauseEnableControl1, 0x0a},
        {mt76::kRfBypass0, 0x7f000000},
        {mt76::kRfSetting0, 0x1a800000},
        {mt76::kXifsTimeCfg, 0x33a40e0a},
        {mt76::kFceL2Stuff, 0x03ff0223},
        {mt76::kTxRtsCfg, 0},
        {mt76::kBeaconTimeCfg, 0x0640},
        {mt76::kExtCcaCfg, 0xf0e4},
        {mt76::kChTimeCfg, 0x015f},
    };
    for (const auto &r : kRegs) {
        kern_return_t ret = WriteReg(r.addr, r.val);
        if (ret != kIOReturnSuccess) return ret;
    }
    return kIOReturnSuccess;
}

kern_return_t XoneDongle::CalibrateCrystal() {
    uint8_t trim[4] = {};
    kern_return_t ret = ReadEfuse(mt76::kEeXtalTrim2, trim, sizeof(trim));
    if (ret != kIOReturnSuccess) return ret;

    uint16_t val = static_cast<uint16_t>((trim[3] << 8) | trim[2]);
    int8_t offset = static_cast<int8_t>(val & 0x7FU);
    if ((val & 0xFFU) == 0xFFU) {
        offset = 0;
    } else if (val & 0x80U) {
        offset = static_cast<int8_t>(-offset);
    }

    val >>= 8;
    if (val == 0 || val == 0xFFU) {
        ret = ReadEfuse(mt76::kEeXtalTrim1, trim, sizeof(trim));
        if (ret != kIOReturnSuccess) return ret;
        val = static_cast<uint16_t>(trim[2]);
        if (val == 0 || val == 0xFFU) val = 0x14;
    }

    uint32_t c2 = static_cast<uint32_t>((static_cast<int>(val & 0x7FU) + offset) & 0x7F);
    uint32_t ctrl = 0;
    ret = ReadReg(mt76::kXoCtrl5 | mt76::kVendTypeCfg, &ctrl);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kXoCtrl5 | mt76::kVendTypeCfg,
                   (ctrl & ~mt76::kXoCtrl5C2ValMask) | (c2 << 8));
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kXoCtrl6 | mt76::kVendTypeCfg, mt76::kXoCtrl6C2Ctrl);
    if (ret != kIOReturnSuccess) return ret;
    return WriteReg(mt76::kCmbCtrl, 0x0091A7FF);
}

kern_return_t XoneDongle::InitAddress() {
    kern_return_t ret = ReadEfuse(mt76::kEeMacAddr, ivars->mac, sizeof(ivars->mac));
    if (ret != kIOReturnSuccess) return ret;

    // Xbox controllers only connect to MACs prefixed with 62:45:bx.
    if (ivars->mac[0] != 0x62) {
        ivars->mac[0] = 0x62;
        ivars->mac[1] = 0x45;
        ivars->mac[2] = 0xBD;
    }

    ret = WriteBurst(mt76::kMacAddrDw0, ivars->mac, sizeof(ivars->mac));
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteBurst(mt76::kMacBssidDw0, ivars->mac, sizeof(ivars->mac));
    if (ret != kIOReturnSuccess) return ret;
    return SendMsCommand(mt76::kMsSetMacAddress, ivars->mac, sizeof(ivars->mac));
}

kern_return_t XoneDongle::SetIdleTime() {
    uint32_t idle = 64;
    return SendMsCommand(mt76::kMsSetIdleTime, &idle, sizeof(idle));
}

kern_return_t XoneDongle::CalibrateRadio() {
    kern_return_t ret = WriteReg(mt76::kBbpAgc8, 0x18365EFA);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kBbpAgc9, 0x18365EFA);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kMacSysCtrl, 0);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kRfBypass0, 0);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteReg(mt76::kRfSetting0, 0);
    if (ret != kIOReturnSuccess) return ret;

    ret = Calibrate(mt76::kCalTempSensor, 0);
    if (ret != kIOReturnSuccess) return ret;
    ret = Calibrate(mt76::kCalRxdcoc, 1);
    if (ret != kIOReturnSuccess) return ret;
    ret = Calibrate(mt76::kCalRc, 0);
    if (ret != kIOReturnSuccess) return ret;

    return WriteReg(mt76::kMacSysCtrl, mt76::kMacSysCtrlEnableRx | mt76::kMacSysCtrlEnableTx);
}

kern_return_t XoneDongle::InitChannels() {
    kern_return_t ret = WriteReg(mt76::kRxFiltrCfg, 0x014F13);
    if (ret != kIOReturnSuccess) return ret;

    memcpy(ivars->channels, kDefaultChannels, sizeof(kDefaultChannels));
    uint32_t bestIdx = mt76::kNumChannels - 1;
    int bestPower = 0;
    bool found5Ghz = false;

    for (uint32_t i = 0; i < mt76::kNumChannels; i++) {
        mt76::Channel &chan = ivars->channels[i];
        uint16_t addr = chan.bandwidth == mt76::kBw20
            ? mt76::kEeTxPower0Start2G
            : static_cast<uint16_t>(mt76::kEeTxPower0Start5G +
                                    chan.group * mt76::kTxPowerGroupSize5G);
        uint8_t idx = chan.bandwidth == mt76::kBw20 ? 4 : 5;
        uint8_t entry[8] = {};
        ret = ReadEfuse(addr, entry, sizeof(entry));
        if (ret != kIOReturnSuccess) return ret;

        uint8_t target = entry[idx];
        uint8_t offset = entry[idx + chan.band];
        if (offset & 0x80U) {
            uint8_t delta = offset & 0x3FU;
            chan.power = (offset & 0x40U) ? static_cast<uint8_t>(target + delta)
                                          : static_cast<uint8_t>(target - delta);
        } else {
            chan.power = target;
        }

        ret = SwitchChannel(i);
        if (ret != kIOReturnSuccess) return ret;

        bool is5Ghz = chan.bandwidth != mt76::kBw20;
        if (chan.power > bestPower || (is5Ghz && !found5Ghz && chan.power > 0)) {
            bestIdx = i;
            bestPower = chan.power;
            found5Ghz = is5Ghz;
        }
    }

    ivars->channelIdx = bestIdx;
    ret = WriteReg(mt76::kRxFiltrCfg, 0x017F17);
    if (ret != kIOReturnSuccess) return ret;

    ivars->channels[bestIdx].scan = true;
    ret = SwitchChannel(bestIdx);
    if (ret != kIOReturnSuccess) return ret;
    ret = SetPowerMode(mt76::kRadioOff);
    if (ret != kIOReturnSuccess) return ret;
    IOSleep(50);
    ret = SetPowerMode(mt76::kRadioOn);
    if (ret != kIOReturnSuccess) return ret;
    ivars->channels[bestIdx].scan = false;
    ret = SwitchChannel(bestIdx);
    if (ret != kIOReturnSuccess) return ret;

    // Set channel candidates
    uint32_t candidates[2 + mt76::kNumChannels];
    uint32_t pos = 0;
    uint8_t bestChan = ivars->channels[bestIdx].index;
    candidates[pos++] = 1;
    candidates[pos++] = bestChan;
    candidates[pos++] = mt76::kNumChannels - 1;
    for (uint32_t i = 0; i < mt76::kNumChannels; i++) {
        if (ivars->channels[i].index != bestChan) {
            candidates[pos++] = ivars->channels[i].index;
        }
    }
    return SendMsCommand(mt76::kMsSetChanCandidates, candidates, pos * sizeof(uint32_t));
}

kern_return_t XoneDongle::WriteBeacon(bool pair) {
    uint8_t ie[20] = {
        0x00, 0x00, 0xDD, 0x10, 0x00, 0x50, 0xF2, 0x11,
        0x01, 0x10, static_cast<uint8_t>(pair ? 1 : 0), 0xA5, 0x30, 0x99, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00,
    };
    ie[14] = ivars->channels[ivars->channelIdx].index;

    constexpr uint32_t kMgmtLen = sizeof(mt76::Hdr3Addr) + sizeof(mt76::BeaconFixed);
    uint8_t buf[sizeof(mt76::TxWI) + kMgmtLen + sizeof(ie)] = {};

    mt76::TxWI txwi = {};
    txwi.flags = mt76::kTxwiFlagsTs;
    txwi.rate = mt76::kTxwiRateOfdm;
    txwi.ackCtl = mt76::kTxwiAckCtlNseq;
    txwi.lenCtl = static_cast<uint16_t>(kMgmtLen + sizeof(ie));

    mt76::Hdr3Addr hdr = {};
    hdr.frameControl = mt76::kFcFtypeMgmt | mt76::kFcStypeBeacon;
    memset(hdr.addr1, 0xFF, 6);
    memcpy(hdr.addr2, ivars->mac, 6);
    memcpy(hdr.addr3, ivars->mac, 6);

    mt76::BeaconFixed fixed = {};
    fixed.beaconInt = 100;
    fixed.capabInfo = 0xC631;

    uint32_t off = 0;
    memcpy(buf + off, &txwi, sizeof(txwi)); off += sizeof(txwi);
    memcpy(buf + off, &hdr, sizeof(hdr));   off += sizeof(hdr);
    memcpy(buf + off, &fixed, sizeof(fixed)); off += sizeof(fixed);
    memcpy(buf + off, ie, sizeof(ie));      off += sizeof(ie);

    return WriteBurst(mt76::kBeaconBase, buf, off);
}

kern_return_t XoneDongle::SetPairing(bool enable) {
    kern_return_t ret = WriteReg(mt76::kRxFiltrCfg, enable ? 0x014F13 : 0x017F17);
    if (ret != kIOReturnSuccess) return ret;
    ret = WriteBeacon(enable);
    if (ret != kIOReturnSuccess) return ret;
    return WriteReg(mt76::kBeaconTimeCfg,
                    mt76::kBeaconTimeCfgBcnTx | mt76::kBeaconTimeCfgTbttEn |
                        mt76::kBeaconTimeCfgSyncAp | mt76::kBeaconTimeCfgTimerEn | 0x0640U);
}

kern_return_t XoneDongle::InitRadio() {
    ivars->respMisses = 0;
    __c11_atomic_store(&ivars->waitResp, true, __ATOMIC_RELEASE);

    uint32_t qsel[2] = {mt76::kFuncQSelect, 1};
    kern_return_t ret = SendCommand(mt76::kCmdFunSetOp, qsel, sizeof(qsel), false);
    if (ret == kIOReturnSuccess) ret = SetPowerMode(mt76::kRadioOn);
    if (ret == kIOReturnSuccess) ret = LoadCr(mt76::kCrRfBbp);
    if (ret == kIOReturnSuccess) ret = InitRegisters();
    if (ret == kIOReturnSuccess) ret = ClearKeys();
    if (ret == kIOReturnSuccess) ret = CalibrateCrystal();
    if (ret == kIOReturnSuccess) ret = InitAddress();
    if (ret == kIOReturnSuccess) ret = SetIdleTime();
    if (ret == kIOReturnSuccess) ret = CalibrateRadio();
    if (ret == kIOReturnSuccess) ret = InitChannels();
    if (ret == kIOReturnSuccess) {
        IOSleep(1000);
        ret = SetWowTraffic(mt76::kWowToFirmware);
    }
    if (ret == kIOReturnSuccess) ret = SetWowEnable(false);
    if (ret == kIOReturnSuccess) ret = SetPairing(false);

    __c11_atomic_store(&ivars->waitResp, false, __ATOMIC_RELEASE);
    return ret;
}

// MARK: - Client Operations (workQueue)

kern_return_t XoneDongle::PairClient(const uint8_t addr[6]) {
    static const uint8_t kData[] = {0x00, 0x45, 0x55, 0x01, 0x0F, 0x8F, 0xFF, 0x87, 0x1F};
    uint8_t frame[sizeof(mt76::Hdr3Addr) + 2 + sizeof(kData)] = {};
    mt76::Hdr3Addr hdr = {};
    hdr.frameControl = mt76::kFcFtypeMgmt | mt76::kFcStypeReserved;
    memcpy(hdr.addr1, addr, 6);
    memcpy(hdr.addr2, ivars->mac, 6);
    memcpy(hdr.addr3, ivars->mac, 6);
    memcpy(frame, &hdr, sizeof(hdr));
    frame[sizeof(hdr)] = static_cast<uint8_t>(mt76::kFcStypeReserved);
    frame[sizeof(hdr) + 1] = mt76::kClientPairResp;
    memcpy(frame + sizeof(hdr) + 2, kData, sizeof(kData));
    return SendWlan(frame, sizeof(frame));
}

kern_return_t XoneDongle::AssociateClient(uint8_t wcid, const uint8_t addr[6]) {
    uint8_t addData[8] = {static_cast<uint8_t>(wcid - 1), 0, 0, 0, 0x40, 0x1F, 0, 0};
    kern_return_t ret = WriteBurst(mt76::wcidAddr(wcid), addr, 6);
    if (ret != kIOReturnSuccess) return ret;
    ret = SendMsCommand(mt76::kMsAddClient, addData, sizeof(addData));
    if (ret != kIOReturnSuccess) return ret;

    uint8_t frame[sizeof(mt76::Hdr3Addr) + sizeof(mt76::AssocRespFixed) + 8] = {};
    mt76::Hdr3Addr hdr = {};
    hdr.frameControl = mt76::kFcFtypeMgmt | mt76::kFcStypeAssocResp;
    memcpy(hdr.addr1, addr, 6);
    memcpy(hdr.addr2, ivars->mac, 6);
    memcpy(hdr.addr3, ivars->mac, 6);

    mt76::AssocRespFixed fixed = {};
    fixed.statusCode = 0x0110;
    fixed.aid = 0x0F00;

    memcpy(frame, &hdr, sizeof(hdr));
    memcpy(frame + sizeof(hdr), &fixed, sizeof(fixed));
    return SendWlan(frame, sizeof(frame));
}

kern_return_t XoneDongle::RemoveClientHw(uint8_t wcid) {
    uint8_t remData[4] = {static_cast<uint8_t>(wcid - 1), 0, 0, 0};
    uint8_t zero16[16] = {};
    kern_return_t ret = SendMsCommand(mt76::kMsRemoveClient, remData, sizeof(remData));
    if (ret != kIOReturnSuccess) return ret;
    WriteBurst(mt76::wcidAddr(wcid), zero16, 6);
    WriteBurst(mt76::wcidIv(wcid), zero16, 8);
    WriteBurst(mt76::wcidAttr(wcid), zero16, 4);
    return WriteBurst(mt76::wcidKey(wcid), zero16, 16);
}

void XoneDongle::HandleTogglePairing(bool enable) {
    if (!ivars->radioReady || ivars->pairing == enable) return;
    if (SetPairing(enable) != kIOReturnSuccess) {
        SetPairing(false);
        return;
    }
    ivars->pairing = enable;
    uint32_t led = enable ? mt76::kLedBlink : (ivars->clientCount > 0 ? mt76::kLedOn : mt76::kLedOff);
    SetLedMode(led);

    if (enable) {
        ivars->pairingDeadlineMs = nowMs() + kPairingMs;
        ivars->pairingScanIdx = ivars->channelIdx;
        __c11_atomic_store(&ivars->lastWlanRxMs, nowMs(), __ATOMIC_RELEASE);
        ivars->pairTimer->SetEnable(true);
        uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + kPairScanMs * 1000000ULL;
        ivars->pairTimer->WakeAtTime(kIOTimerClockUptimeRaw, deadline, 200000000ULL);
        PublishStatus("Pairing mode active (60s)", "Pairing button pressed");
    } else {
        ivars->pairTimer->SetEnable(false);
        PublishStatus(ivars->clientCount > 0 ? "Gamepad active" : "Radio ready",
                      "Pairing disabled");
    }
}

void IMPL(XoneDongle, PairTick) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE) || !ivars->pairing) return;
    uint64_t now = nowMs();
    if (now >= ivars->pairingDeadlineMs) {
        HandleTogglePairing(false);
        return;
    }
    uint64_t lastRx = __c11_atomic_load(&ivars->lastWlanRxMs, __ATOMIC_ACQUIRE);
    if (ivars->clientCount == 0 && now >= lastRx + kPairScanMs) {
        ivars->pairingScanIdx = (ivars->pairingScanIdx + 1) % mt76::kNumChannels;
        if (SwitchChannel(ivars->pairingScanIdx) == kIOReturnSuccess) {
            ivars->channelIdx = ivars->pairingScanIdx;
            WriteBeacon(true);
            char msg[64];
            snprintf(msg, sizeof(msg), "Pairing scan -> ch %u", ivars->channels[ivars->channelIdx].index);
            PublishStatus("Pairing mode active", msg);
        }
        __c11_atomic_store(&ivars->lastWlanRxMs, now, __ATOMIC_RELEASE);
    }
    uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + kPairScanMs * 1000000ULL;
    ivars->pairTimer->WakeAtTime(kIOTimerClockUptimeRaw, deadline, 200000000ULL);
}

void XoneDongle::HandlePairClient(const uint8_t addr[6]) {
    if (!ivars->radioReady) return;
    if (PairClient(addr) == kIOReturnSuccess) {
        char msg[80];
        snprintf(msg, sizeof(msg), "Paired %02x:%02x:%02x:%02x:%02x:%02x",
                 addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
        PublishStatus("Radio ready", msg);
        HandleTogglePairing(false);
    }
}

void XoneDongle::HandleAddClient(const uint8_t addr[6]) {
    if (!ivars->radioReady) return;
    for (uint32_t i = 0; i < mt76::kMaxClients; i++) {
        if (ivars->clients[i].active && memcmp(ivars->clients[i].addr, addr, 6) == 0) {
            return;  // already associated
        }
    }
    uint32_t slot = mt76::kMaxClients;
    for (uint32_t i = 0; i < mt76::kMaxClients; i++) {
        if (!ivars->clients[i].active) {
            slot = i;
            break;
        }
    }
    if (slot == mt76::kMaxClients) return;

    uint8_t wcid = static_cast<uint8_t>(slot + 1);
    if (AssociateClient(wcid, addr) != kIOReturnSuccess) return;

    ivars->clients[slot] = {};
    ivars->clients[slot].active = true;
    ivars->clients[slot].wcid = wcid;
    ivars->clients[slot].gipSeq = 1;
    memcpy(ivars->clients[slot].addr, addr, 6);
    ivars->clients[slot].associatedAtMs = nowMs();
    ivars->clientCount++;

    if (!ivars->pairing) SetLedMode(mt76::kLedOn);

    char msg[96];
    snprintf(msg, sizeof(msg), "Associated wcid=%u (%02x:%02x:%02x:%02x:%02x:%02x)", wcid,
             addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
    PublishStatus("Controller associated", msg);
}

void XoneDongle::HandleRemoveClient(uint8_t wcid, const uint8_t *addr) {
    if (wcid == 0 || wcid > mt76::kMaxClients) return;
    ClientSlot &c = ivars->clients[wcid - 1];
    if (!c.active) return;
    if (addr && memcmp(c.addr, addr, 6) != 0) return;

    c.active = false;
    if (c.pad) {
        c.pad->Terminate(0);
        OSSafeReleaseNULL(c.pad);
    }
    OSSafeReleaseNULL(c.reportBuf);
    c.reportBytes = nullptr;
    if (ivars->clientCount > 0) ivars->clientCount--;
    RemoveClientHw(wcid);
    if (ivars->clientCount == 0 && !ivars->pairing) SetLedMode(mt76::kLedOff);

    char msg[64];
    snprintf(msg, sizeof(msg), "Disconnected wcid=%u", wcid);
    PublishStatus(ivars->clientCount > 0 ? "Controller associated" : "Radio ready", msg);
}

// MARK: - GIP Framing & XonePad Bridge (workQueue)

kern_return_t XoneDongle::SendGipPacket(uint8_t wcid, uint8_t cmd, uint8_t opts, uint8_t seq,
                                        const void *payload, uint8_t payloadLen) {
    if (wcid == 0 || wcid > mt76::kMaxClients || payloadLen > 58) return kIOReturnBadArgument;
    ClientSlot &c = ivars->clients[wcid - 1];
    if (!c.active) return kIOReturnNotReady;

    if (seq == 0) {
        if (c.gipSeq == 0) c.gipSeq = 1;
        seq = c.gipSeq++;
        if (c.gipSeq == 0) c.gipSeq = 1;
    }

    uint8_t gipBuf[4 + 58] = {};
    uint32_t gipHdrLen = gip::encodeSimpleHeader(gipBuf, cmd, opts, seq, payloadLen);
    if (payload && payloadLen > 0) memcpy(gipBuf + gipHdrLen, payload, payloadLen);
    uint32_t gipLen = gipHdrLen + payloadLen;

    uint8_t wcidInfo[8] = {0x00, 0x00, 0x00, static_cast<uint8_t>(wcid - 1), 0, 0, 0, 0};

    mt76::TxWI txwi = {};
    txwi.flags = mt76::kTxwiFlagsMpduDensity4;
    txwi.rate = mt76::kTxwiRateOfdm;
    txwi.ackCtl = mt76::kTxwiAckCtlReq;
    txwi.wcid = static_cast<uint8_t>(wcid - 1);
    txwi.lenCtl = static_cast<uint16_t>(sizeof(mt76::QosHdr) + gipLen);

    mt76::QosHdr qos = {};
    qos.frameControl = mt76::kFcFtypeData | mt76::kFcStypeQosData | mt76::kFcFromDs;
    qos.durationId = 144;
    memcpy(qos.addr1, c.addr, 6);
    memcpy(qos.addr2, ivars->mac, 6);
    memcpy(qos.addr3, ivars->mac, 6);

    uint8_t body[sizeof(wcidInfo) + sizeof(txwi) + sizeof(qos) + 2 + sizeof(gipBuf)] = {};
    uint32_t off = 0;
    memcpy(body + off, wcidInfo, sizeof(wcidInfo)); off += sizeof(wcidInfo);
    memcpy(body + off, &txwi, sizeof(txwi));        off += sizeof(txwi);
    memcpy(body + off, &qos, sizeof(qos));          off += sizeof(qos);
    off += 2;  // 2-byte L2 padding between QoS header and GIP payload
    memcpy(body + off, gipBuf, gipLen);             off += gipLen;

    return SendCommand(mt76::kCmdNone, body, off, false);
}

bool XoneDongle::CopyPendingSerial(char *out, uint32_t outSize) {
    if (!ivars || !out || outSize == 0 || ivars->pendingSerial[0] == '\0') return false;
    strlcpy(out, ivars->pendingSerial, outSize);
    return true;
}

void XoneDongle::CreatePadForClient(uint8_t wcid) {
    ClientSlot &c = ivars->clients[wcid - 1];
    if (c.pad) return;

    snprintf(ivars->pendingSerial, sizeof(ivars->pendingSerial),
             "%02X%02X%02X%02X%02X%02X",
             c.addr[0], c.addr[1], c.addr[2], c.addr[3], c.addr[4], c.addr[5]);

    if (!c.reportBuf) {
        kern_return_t r = IOBufferMemoryDescriptor::Create(
            kIOMemoryDirectionInOut, gip::kHidReportSize, 0, &c.reportBuf);
        if (r != kIOReturnSuccess || !c.reportBuf) return;
        if (c.reportBuf->SetLength(gip::kHidReportSize) != kIOReturnSuccess) return;
        IOAddressSegment seg = {};
        if (c.reportBuf->GetAddressRange(&seg) != kIOReturnSuccess || seg.address == 0 ||
            seg.length < gip::kHidReportSize) {
            return;
        }
        c.reportBytes = reinterpret_cast<uint8_t *>(seg.address);
    }

    IOService *service = nullptr;
    if (Create(this, "PadProperties", &service) != kIOReturnSuccess || !service) return;
    c.pad = OSDynamicCast(XonePad, service);
    if (!c.pad) {
        service->Terminate(0);
        OSSafeReleaseNULL(service);
        return;
    }
    c.pad->SetWcid(wcid);
}

void XoneDongle::HandleGipRx(uint8_t wcid, const uint8_t *data, uint32_t len, uint64_t ts) {
    if (wcid == 0 || wcid > mt76::kMaxClients) return;
    ClientSlot &c = ivars->clients[wcid - 1];
    if (!c.active) return;

    uint32_t pos = 0;
    while (pos + 4 <= len) {
        gip::Header hdr = {};
        uint32_t hdrLen = gip::decodeHeader(data + pos, len - pos, &hdr);
        if (hdrLen == 0 || pos + hdrLen + hdr.packetLength > len) break;

        const uint8_t *pkt = data + pos + hdrLen;
        uint32_t pktLen = hdr.packetLength;
        pos += hdrLen + pktLen;

        if (hdr.options & gip::kOptAcknowledge) {
            uint8_t ack[9] = {};
            ack[1] = hdr.command;
            ack[2] = hdr.options;
            uint16_t l16 = static_cast<uint16_t>(pktLen);
            memcpy(ack + 3, &l16, 2);
            SendGipPacket(wcid, gip::kCmdAcknowledge, gip::kOptInternal, hdr.sequence, ack,
                          sizeof(ack));
        }

        switch (hdr.command) {
            case gip::kCmdAnnounce: {
                if (!c.announced) {
                    c.announced = true;
                    uint8_t pwrOn = 0x00;
                    SendGipPacket(wcid, gip::kCmdPower, gip::kOptInternal, 0, &pwrOn, 1);
                    uint8_t ledOn[3] = {0x00, 0x01, 20};
                    SendGipPacket(wcid, gip::kCmdLed, gip::kOptInternal, 0, ledOn, sizeof(ledOn));
                    uint8_t authDone[2] = {0x01, 0x00};
                    SendGipPacket(wcid, gip::kCmdAuthenticate, gip::kOptInternal, 0, authDone,
                                  sizeof(authDone));
                    gip::RumblePacket stopRumble = {};
                    stopRumble.motors = 0x0F;
                    stopRumble.duration = 0xFF;
                    stopRumble.repeat = 0xEB;
                    SendGipPacket(wcid, gip::kCmdRumble, 0x00, 0, &stopRumble, sizeof(stopRumble));
                    CreatePadForClient(wcid);
                    if (ivars->pairing) HandleTogglePairing(false);

                    uint16_t vid = 0, pid = 0;
                    if (pktLen >= 12) {
                        memcpy(&vid, pkt + 8, 2);
                        memcpy(&pid, pkt + 10, 2);
                    }
                    char msg[96];
                    snprintf(msg, sizeof(msg), "Gamepad ready (wcid=%u %04x:%04x)", wcid, vid, pid);
                    PublishStatus("Gamepad active", msg);
                }
                break;
            }
            case gip::kCmdStatus:
                if (pktLen >= 1 && (pkt[0] & 0x80U) == 0) {
                    HandleRemoveClient(wcid, nullptr);
                    return;
                }
                break;
            case gip::kCmdVirtualKey:
                if (pktLen >= 2 && pkt[1] == 0x5B) {
                    c.guideDown = pkt[0] != 0;
                    if (c.pad && c.reportBytes) {
                        gip::translateInput(c.reportBytes, c.lastInput, c.guideDown);
                        c.pad->handleReport(ts, c.reportBuf, gip::kHidReportSize);
                    }
                }
                break;
            case gip::kCmdInput:
                if (pktLen >= sizeof(gip::InputPacket)) {
                    memcpy(&c.lastInput, pkt, sizeof(gip::InputPacket));
                    if (!c.gotInput) {
                        c.gotInput = true;
                        PublishStatus("Gamepad active", "Streaming live gamepad input!");
                    }
                    if (c.pad && c.reportBytes) {
                        gip::translateInput(c.reportBytes, c.lastInput, c.guideDown);
                        c.pad->handleReport(ts, c.reportBuf, gip::kHidReportSize);
                    }
                }
                break;
            default:
                break;
        }
    }
}

void XoneDongle::SendRumble(uint8_t wcid, uint8_t motors, uint8_t lt, uint8_t rt,
                            uint8_t left, uint8_t right, uint8_t duration,
                            uint8_t delay, uint8_t repeat) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE) || !ivars->workQueue) return;
    gip::RumblePacket pkt = {};
    pkt.motors = motors;
    pkt.leftTrigger = lt;
    pkt.rightTrigger = rt;
    pkt.left = left;
    pkt.right = right;
    pkt.duration = duration;
    pkt.delay = delay;
    pkt.repeat = repeat;

    this->retain();
    ivars->workQueue->DispatchAsync(^{
        if (!__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) {
            SendGipPacket(wcid, gip::kCmdRumble, 0x00, 0, &pkt, sizeof(pkt));
        }
        this->release();
    });
}

// MARK: - Async RX Loops (default queue)

void XoneDongle::StartRxLoops() {
    for (uint32_t i = 0; i < kNumCmdRx; i++) SubmitCmdRead(i);
    for (uint32_t i = 0; i < kNumWlanRx; i++) SubmitWlanRead(i);
}

void XoneDongle::SubmitCmdRead(uint32_t slot) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return;
    ivars->inCmdPipe->AsyncIO(ivars->cmdRxBuf[slot], mt76::kLenCmdPkt, ivars->cmdRxAction[slot], 0);
}

void XoneDongle::SubmitWlanRead(uint32_t slot) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return;
    ivars->inWlanPipe->AsyncIO(ivars->wlanRxBuf[slot], mt76::kLenWlanPkt, ivars->wlanRxAction[slot], 0);
}

void IMPL(XoneDongle, CmdReadDone) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return;
    uint32_t slot = static_cast<RxSlotContext *>(action->GetReference())->index;
    if (status == kIOReturnSuccess && actualByteCount > 0) {
        uint32_t len = actualByteCount <= mt76::kLenCmdPkt ? actualByteCount : mt76::kLenCmdPkt;
        ProcessMessage(ivars->cmdRxBytes[slot], len, completionTimestamp);
    }
    if (status != kIOReturnAborted && status != kIOReturnNoDevice) {
        SubmitCmdRead(slot);
    }
}

void IMPL(XoneDongle, WlanReadDone) {
    if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return;
    uint32_t slot = static_cast<RxSlotContext *>(action->GetReference())->index;
    if (status == kIOReturnSuccess && actualByteCount > 0) {
        uint32_t len = actualByteCount <= mt76::kLenWlanPkt ? actualByteCount : mt76::kLenWlanPkt;
        ProcessMessage(ivars->wlanRxBytes[slot], len, completionTimestamp);
    }
    if (status != kIOReturnAborted && status != kIOReturnNoDevice) {
        SubmitWlanRead(slot);
    }
}

void XoneDongle::ProcessMessage(const uint8_t *data, uint32_t len, uint64_t ts) {
    if (len < mt76::kCmdHdrLen * 2) return;
    uint32_t info = 0;
    memcpy(&info, data, sizeof(info));
    uint8_t port = static_cast<uint8_t>((info >> 27) & 0x07U);
    uint8_t seq  = static_cast<uint8_t>((info >> 16) & 0x0FU);
    uint8_t evt  = static_cast<uint8_t>((info >> 20) & 0x0FU);

    if (port == mt76::kCpuRxPort && seq != 0 && evt <= mt76::kEvtCmdRetry) {
        __c11_atomic_store(&ivars->lastResp, (static_cast<uint32_t>(evt) << 8) | seq,
                           __ATOMIC_RELEASE);
        return;
    }
    if (seq == 0x01) return;

    const uint8_t *body = data + mt76::kCmdHdrLen;
    uint32_t bodyLen = len - mt76::kCmdHdrLen * 2;

    if (port == mt76::kWlanPort) {
        ProcessWlan(body, bodyLen, ts);
        return;
    }
    if (port != mt76::kCpuRxPort) return;

    switch (evt) {
        case mt76::kEvtButton:
            __c11_atomic_store(&ivars->lastWlanRxMs, nowMs(), __ATOMIC_RELEASE);
            this->retain();
            ivars->workQueue->DispatchAsync(^{
                HandleTogglePairing(true);
                this->release();
            });
            break;
        case mt76::kEvtPacketRx:
            ProcessWlan(body, bodyLen, ts);
            break;
        case mt76::kEvtClientLost:
            if (bodyLen >= 1) {
                uint8_t wcid = body[0];
                this->retain();
                ivars->workQueue->DispatchAsync(^{
                    HandleRemoveClient(wcid, nullptr);
                    this->release();
                });
            }
            break;
        default:
            break;
    }
}

void XoneDongle::ProcessWlan(const uint8_t *data, uint32_t len, uint64_t ts) {
    if (len < sizeof(mt76::RxWI)) return;
    mt76::RxWI rxwi = {};
    memcpy(&rxwi, data, sizeof(rxwi));

    const uint8_t *frame = data + sizeof(mt76::RxWI);
    uint32_t frameLen = len - sizeof(mt76::RxWI);
    uint32_t hdrLen = get80211HdrLen(frame, frameLen);
    if (hdrLen < sizeof(mt76::Hdr3Addr) || frameLen < hdrLen) return;

    uint32_t mpduLen = (rxwi.ctl >> 16) & 0x3FFFU;
    uint8_t wcid = static_cast<uint8_t>(rxwi.ctl & 0xFFU);

    // Handle optional 2-byte L2PAD between 802.11 header and payload.
    uint32_t payloadOff = hdrLen;
    if (rxwi.rxinfo & mt76::kRxInfoL2Pad) {
        if (frameLen < hdrLen + 2) return;
        payloadOff += 2;
        if (mpduLen > frameLen - 2) return;
    } else {
        if (mpduLen > frameLen) return;
    }
    if (mpduLen < hdrLen) return;

    const uint8_t *payload = frame + payloadOff;
    uint32_t payloadLen = mpduLen - hdrLen;

    mt76::Hdr3Addr hdr = {};
    memcpy(&hdr, frame, sizeof(hdr));
    uint16_t type = hdr.frameControl & (mt76::kFcFtypeMask | mt76::kFcStypeMask);

    if (type == (mt76::kFcFtypeData | mt76::kFcStypeQosData)) {
        __c11_atomic_store(&ivars->lastWlanRxMs, nowMs(), __ATOMIC_RELEASE);
        if (payloadLen >= 4 && payloadLen <= sizeof(GipRxBuf::data)) {
            GipRxBuf rx = {};
            rx.wcid = wcid;
            rx.len = payloadLen;
            rx.ts = ts;
            memcpy(rx.data, payload, payloadLen);
            this->retain();
            ivars->workQueue->DispatchAsync(^{
                HandleGipRx(rx.wcid, rx.data, rx.len, rx.ts);
                this->release();
            });
        }
        return;
    }

    if (type == (mt76::kFcFtypeMgmt | mt76::kFcStypeAssocReq)) {
        if (nowMs() < __c11_atomic_load(&ivars->assocIgnoreUntilMs, __ATOMIC_ACQUIRE)) return;
        if (!isValidUnicastMac(hdr.addr2)) return;
        if (memcmp(hdr.addr1, ivars->mac, 6) != 0) return;
        __c11_atomic_store(&ivars->lastWlanRxMs, nowMs(), __ATOMIC_RELEASE);
        MacAddr mac = {};
        memcpy(mac.b, hdr.addr2, 6);
        this->retain();
        ivars->workQueue->DispatchAsync(^{
            HandleAddClient(mac.b);
            this->release();
        });
        return;
    }

    if (type == (mt76::kFcFtypeMgmt | mt76::kFcStypeDisassoc)) {
        MacAddr mac = {};
        memcpy(mac.b, hdr.addr2, 6);
        this->retain();
        ivars->workQueue->DispatchAsync(^{
            HandleRemoveClient(wcid, mac.b);
            this->release();
        });
        return;
    }

    if (type == (mt76::kFcFtypeMgmt | mt76::kFcStypeReserved)) {
        if (payloadLen >= 2 && payload[0] == static_cast<uint8_t>(mt76::kFcStypeReserved) &&
            payload[1] == mt76::kClientPairReq) {
            if (__c11_atomic_load(&ivars->assocIgnoreUntilMs, __ATOMIC_ACQUIRE) == UINT64_MAX) {
                return;
            }
            __c11_atomic_store(&ivars->lastWlanRxMs, nowMs(), __ATOMIC_RELEASE);
            MacAddr mac = {};
            memcpy(mac.b, hdr.addr2, 6);
            this->retain();
            ivars->workQueue->DispatchAsync(^{
                HandlePairClient(mac.b);
                this->release();
            });
        }
    }
}

// MARK: - Bring-Up Sequence (workQueue)

void XoneDongle::BringUp() {
    __c11_atomic_store(&ivars->assocIgnoreUntilMs, UINT64_MAX, __ATOMIC_RELEASE);

    kern_return_t ret = ReadReg(mt76::kAsicVersion, &ivars->asicVersion);
    if (ret != kIOReturnSuccess) {
        char msg[64];
        snprintf(msg, sizeof(msg), "ReadReg(ASIC) failed: 0x%x", ret);
        PublishStatus("Bring-up failed", msg);
        return;
    }

    ReadEfuse(mt76::kEeMacAddr, ivars->mac, sizeof(ivars->mac));
    PublishStatus("Loading MT7612U firmware...", "ASIC & eFuse read OK");

    const uint8_t *fwData =
        ivars->productID == mt76::kPidGen2 ? xone_fw::kFw02FE : xone_fw::kFw02E6;
    uint32_t fwSize =
        ivars->productID == mt76::kPidGen2 ? xone_fw::kFw02FESize : xone_fw::kFw02E6Size;

    ret = kIOReturnError;
    for (int attempt = 0; attempt < 3; attempt++) {
        ret = LoadFirmware(fwData, fwSize);
        if (ret == kIOReturnSuccess || __c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) break;
        IOSleep(1000);
    }
    if (ret != kIOReturnSuccess) {
        char msg[64];
        snprintf(msg, sizeof(msg), "LoadFirmware failed: 0x%x", ret);
        PublishStatus("Firmware load failed", msg);
        return;
    }

    PublishStatus("Initializing MT7612U radio...", "Firmware booted OK");
    StartRxLoops();

    ret = kIOReturnError;
    for (int attempt = 0; attempt < 3; attempt++) {
        ret = InitRadio();
        if (ret == kIOReturnSuccess || __c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) break;
        IOSleep(500);
    }
    if (ret != kIOReturnSuccess) {
        char msg[64];
        snprintf(msg, sizeof(msg), "InitRadio failed: 0x%x", ret);
        PublishStatus("Radio init failed", msg);
        return;
    }

    ivars->radioReady = true;
    __c11_atomic_store(&ivars->assocIgnoreUntilMs, nowMs() + kAssocSettleMs, __ATOMIC_RELEASE);
    char msg[64];
    snprintf(msg, sizeof(msg), "Channel %u active — press pair button on dongle",
             ivars->channels[ivars->channelIdx].index);
    PublishStatus("Radio ready", msg);
}
