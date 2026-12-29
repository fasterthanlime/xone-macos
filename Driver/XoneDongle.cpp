// SPDX-License-Identifier: GPL-2.0-or-later
//
// Stage 1 MT7612U bring-up ported from https://github.com/dlundqvist/xone (transport/mt76.c).
#include <DriverKit/DriverKit.h>
#include <os/log.h>
#include <string.h>
#include <time.h>
#include <USBDriverKit/USBDriverKit.h>
#include "FirmwareData.h"
#include "MT76Defs.h"
#include "XoneDongle.h"

namespace {
constexpr uint32_t kUsbTimeoutMs = 1000;
constexpr uint32_t kPollRetries  = 50;
constexpr uint32_t kFwBufSize    = mt76::kCmdHdrLen + mt76::kFwChunkSize + 4 + mt76::kCmdHdrLen;

constexpr uint8_t kReqTypeVendorIn  = 0xC0;  // Device-to-host | Vendor | Device
constexpr uint8_t kReqTypeVendorOut = 0x40;  // Host-to-device | Vendor | Device

uint64_t nowMs() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000ULL;
}
}  // namespace

struct XoneDongle_IVars {
    IODispatchQueue *queue;
    IOUSBHostInterface *interface;
    IOUSBHostPipe *outPipe;
    IOUSBHostPipe *inWlanPipe;
    IOUSBHostPipe *inCmdPipe;
    IOBufferMemoryDescriptor *ctrlBuf;
    IOBufferMemoryDescriptor *fwBuf;
    IOBufferMemoryDescriptor *drainBuf;
    uint32_t *ctrlWord;
    uint8_t *fwBytes;
    uint16_t productID;
    uint8_t mac[6];
    _Atomic bool stopping;
};

bool XoneDongle::init() {
    if (!super::init()) return false;
    ivars = IONewZero(XoneDongle_IVars, 1);
    return ivars != nullptr;
}

void XoneDongle::free() {
    if (ivars) {
        OSSafeReleaseNULL(ivars->drainBuf);
        OSSafeReleaseNULL(ivars->fwBuf);
        OSSafeReleaseNULL(ivars->ctrlBuf);
        OSSafeReleaseNULL(ivars->inCmdPipe);
        OSSafeReleaseNULL(ivars->inWlanPipe);
        OSSafeReleaseNULL(ivars->outPipe);
        OSSafeReleaseNULL(ivars->interface);
        OSSafeReleaseNULL(ivars->queue);
        ivars->ctrlWord = nullptr;
        ivars->fwBytes = nullptr;
        IOSafeDeleteNULL(ivars, XoneDongle_IVars, 1);
    }
    super::free();
}

kern_return_t IMPL(XoneDongle, Start) {
    auto interface = OSDynamicCast(IOUSBHostInterface, provider);
    if (!interface) return kIOReturnBadArgument;

    kern_return_t ret = Start(provider, SUPERDISPATCH);
    if (ret != kIOReturnSuccess) return ret;

    ret = OpenPipes(interface);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "xone-macos: OpenPipes failed: 0x%x", ret);
        if (ivars->interface) {
            ivars->interface->Close(this, 0);
            OSSafeReleaseNULL(ivars->interface);
        }
        Stop(provider, SUPERDISPATCH);
        return ret;
    }

    os_log(OS_LOG_DEFAULT, "xone-macos: matched Xbox Wireless Adapter (PID 0x%04x)",
           ivars->productID);

    // Run firmware upload & MCU boot asynchronously on our work queue so Start() returns promptly.
    this->retain();
    ivars->queue->DispatchAsync(^{
        BringUp();
        this->release();
    });
    return kIOReturnSuccess;
}

kern_return_t IMPL(XoneDongle, Stop) {
    if (__c11_atomic_exchange(&ivars->stopping, true, __ATOMIC_ACQ_REL)) {
        return kIOReturnSuccess;
    }
    os_log(OS_LOG_DEFAULT, "xone-macos: stopping dongle");
    if (ivars->outPipe) ivars->outPipe->Abort(0, kIOReturnAborted, nullptr);
    if (ivars->inWlanPipe) ivars->inWlanPipe->Abort(0, kIOReturnAborted, nullptr);
    if (ivars->inCmdPipe) ivars->inCmdPipe->Abort(0, kIOReturnAborted, nullptr);
    if (ivars->interface) {
        ivars->interface->Close(this, 0);
        OSSafeReleaseNULL(ivars->interface);
    }
    return Stop(provider, SUPERDISPATCH);
}

kern_return_t XoneDongle::OpenPipes(IOUSBHostInterface *interface) {
    kern_return_t ret = IODispatchQueue::Create("com.bearcove.xone-macos.work", 0, 0, &ivars->queue);
    if (ret != kIOReturnSuccess) return ret;

    ret = interface->Open(this, 0, nullptr);
    if (ret != kIOReturnSuccess) return ret;
    interface->retain();
    ivars->interface = interface;

    // Identify product ID from device descriptor (0x02E6 gen1 vs 0x02FE gen2).
    IOUSBHostDevice *device = nullptr;
    if (interface->CopyDevice(&device) == kIOReturnSuccess && device) {
        if (auto devDesc = device->CopyDeviceDescriptor()) {
            ivars->productID = devDesc->idProduct;
            IOUSBHostFreeDescriptor(devDesc);
        }
        OSSafeReleaseNULL(device);
    }

    ret = interface->CopyPipe(mt76::kEpOut, &ivars->outPipe);
    if (ret != kIOReturnSuccess || !ivars->outPipe) {
        os_log(OS_LOG_DEFAULT, "xone-macos: CopyPipe(0x%02x) failed: 0x%x", mt76::kEpOut, ret);
        return ret != kIOReturnSuccess ? ret : kIOReturnNotFound;
    }
    ret = interface->CopyPipe(mt76::kEpInWlan, &ivars->inWlanPipe);
    if (ret != kIOReturnSuccess || !ivars->inWlanPipe) {
        os_log(OS_LOG_DEFAULT, "xone-macos: CopyPipe(0x%02x) failed: 0x%x", mt76::kEpInWlan, ret);
        return ret != kIOReturnSuccess ? ret : kIOReturnNotFound;
    }
    ret = interface->CopyPipe(mt76::kEpInCmd, &ivars->inCmdPipe);
    if (ret != kIOReturnSuccess || !ivars->inCmdPipe) {
        os_log(OS_LOG_DEFAULT, "xone-macos: CopyPipe(0x%02x) failed: 0x%x", mt76::kEpInCmd, ret);
        return ret != kIOReturnSuccess ? ret : kIOReturnNotFound;
    }

    // Control transfer 4-byte buffer
    ret = interface->CreateIOBuffer(kIOMemoryDirectionInOut, sizeof(uint32_t), &ivars->ctrlBuf);
    if (ret != kIOReturnSuccess) return ret;
    IOAddressSegment ctrlRange = {};
    ret = ivars->ctrlBuf->GetAddressRange(&ctrlRange);
    if (ret != kIOReturnSuccess || ctrlRange.address == 0 || ctrlRange.length < sizeof(uint32_t)) {
        return ret != kIOReturnSuccess ? ret : kIOReturnNoMemory;
    }
    ivars->ctrlWord = reinterpret_cast<uint32_t *>(ctrlRange.address);

    // Firmware bulk OUT buffer (kIOMemoryDirectionInOut required so CPU can write to it in DriverKit)
    ret = interface->CreateIOBuffer(kIOMemoryDirectionInOut, kFwBufSize, &ivars->fwBuf);
    if (ret != kIOReturnSuccess) return ret;
    IOAddressSegment fwRange = {};
    ret = ivars->fwBuf->GetAddressRange(&fwRange);
    if (ret != kIOReturnSuccess || fwRange.address == 0 || fwRange.length < kFwBufSize) {
        return ret != kIOReturnSuccess ? ret : kIOReturnNoMemory;
    }
    ivars->fwBytes = reinterpret_cast<uint8_t *>(fwRange.address);

    // Drain bulk IN buffer for quiescing warm-booted dongles
    ret = interface->CreateIOBuffer(kIOMemoryDirectionInOut, mt76::kDrainLen, &ivars->drainBuf);
    if (ret != kIOReturnSuccess) return ret;

    return kIOReturnSuccess;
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
    *val = *ivars->ctrlWord;  // Apple Silicon & x86_64 are little-endian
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
    // MT_EE_READ == 0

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

// MARK: - Firmware Upload & MCU Boot

kern_return_t XoneDongle::Quiesce() {
    kern_return_t ret = WriteReg(mt76::kMacSysCtrl, 0);
    if (ret != kIOReturnSuccess) return ret;
    IOSleep(20);

    IOUSBHostPipe *pipes[] = {ivars->inWlanPipe, ivars->inCmdPipe};
    uint32_t totalDrained = 0;
    for (IOUSBHostPipe *pipe : pipes) {
        uint64_t end = nowMs() + 250;
        while (nowMs() < end) {
            if (__c11_atomic_load(&ivars->stopping, __ATOMIC_ACQUIRE)) return kIOReturnAborted;
            uint32_t got = 0;
            kern_return_t ioRet = pipe->IO(ivars->drainBuf, mt76::kDrainLen, &got, 20);
            totalDrained += got;
            if (ioRet != kIOReturnSuccess) break;
        }
    }
    if (totalDrained > 0) {
        os_log(OS_LOG_DEFAULT, "xone-macos: quiesce drained %u bytes", totalDrained);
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

        // Build MCU bulk message: 4B header + data + zero-pad to 4B + 4B zero trailer.
        uint32_t info = mt76::kMcuMsgTypeCmd | (mt76::kCpuTxPort << 27) | (chunkLen & 0xFFFFU);
        memcpy(ivars->fwBytes, &info, sizeof(info));
        memcpy(ivars->fwBytes + mt76::kCmdHdrLen, data + pos, dataLen);
        uint32_t padAndTrailer = (chunkLen - dataLen) + mt76::kCmdHdrLen;
        memset(ivars->fwBytes + mt76::kCmdHdrLen + dataLen, 0, padAndTrailer);
        uint32_t totalLen = mt76::kCmdHdrLen + chunkLen + mt76::kCmdHdrLen;

        uint32_t transferred = 0;
        ret = ivars->outPipe->IO(ivars->fwBuf, totalLen, &transferred, kUsbTimeoutMs);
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

    char buildTime[17] = {};
    memcpy(buildTime, hdr->buildTime, 16);
    os_log(OS_LOG_DEFAULT, "xone-macos: firmware build=%{public}s ilm=%u dlm=%u", buildTime, ilmLen,
           dlmLen);

    uint32_t dmaAddr = 0;
    kern_return_t ret = ReadReg(mt76::kFceDmaAddr | mt76::kVendTypeCfg, &dmaAddr);
    if (ret != kIOReturnSuccess) return ret;

    if (dmaAddr != 0) {
        os_log(OS_LOG_DEFAULT, "xone-macos: firmware already running (0x%x), quiescing & resetting",
               dmaAddr);
        ret = Quiesce();
        if (ret != kIOReturnSuccess) return ret;
        ret = ResetFirmware();
        if (ret != kIOReturnSuccess) return ret;
    }

    static const struct {
        uint32_t addr;
        uint32_t val;
    } kSetup[] = {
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

    // RF patch required before LoadIVB so the radio actually transmits beacons (see xone mt76.c).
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

void XoneDongle::BringUp() {
    uint32_t asic = 0;
    kern_return_t ret = ReadReg(mt76::kAsicVersion, &asic);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "xone-macos: ReadReg(MT_ASIC_VERSION) failed: 0x%x", ret);
        return;
    }
    os_log(OS_LOG_DEFAULT, "xone-macos: MT76 ASIC version = 0x%08x", asic);

    ret = ReadEfuse(mt76::kEeMacAddr, ivars->mac, sizeof(ivars->mac));
    if (ret == kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "xone-macos: eFuse MAC = %02x:%02x:%02x:%02x:%02x:%02x",
               ivars->mac[0], ivars->mac[1], ivars->mac[2], ivars->mac[3], ivars->mac[4],
               ivars->mac[5]);
    } else {
        os_log(OS_LOG_DEFAULT, "xone-macos: ReadEfuse(MAC) failed: 0x%x", ret);
    }

    const uint8_t *fwData =
        ivars->productID == mt76::kPidGen2 ? xone_fw::kFw02FE : xone_fw::kFw02E6;
    uint32_t fwSize =
        ivars->productID == mt76::kPidGen2 ? xone_fw::kFw02FESize : xone_fw::kFw02E6Size;

    ret = LoadFirmware(fwData, fwSize);
    if (ret != kIOReturnSuccess) {
        os_log(OS_LOG_DEFAULT, "xone-macos: LoadFirmware failed: 0x%x", ret);
        return;
    }
    os_log(OS_LOG_DEFAULT, "xone-macos: Stage 1 SUCCESS — MT7612U firmware booted and ready!");
}
