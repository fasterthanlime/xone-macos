// SPDX-License-Identifier: GPL-2.0-or-later
//
// Virtual HID gamepad exposing paired Xbox One / Series controllers to macOS as 045e:02fd.
// HID descriptor pattern inspired by https://github.com/jero237/dongle360.
#include <DriverKit/DriverKit.h>
#include <HIDDriverKit/HIDDriverKit.h>
#include "GipProtocol.h"
#include "XoneDongle.h"
#include "XonePad.h"

struct XonePad_IVars {
    XoneDongle *dongle;
    uint8_t wcid;
};

// Xbox Wireless Controller (045e:02fd) HID Report Descriptor:
// Report 1 (17 bytes in): 4x16-bit sticks, 2x10-bit triggers, 4-bit hat, 15 buttons, Back.
// Report 3 (8 payload bytes out): rumble (enable mask, 4 motors, duration, delay, repeat).
static const uint8_t kDescriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xA1, 0x01, 0x85, 0x01,
    0x15, 0x00, 0x27, 0xFF, 0xFF, 0x00, 0x00, 0x75, 0x10, 0x95, 0x02,
    0x09, 0x01, 0xA1, 0x00, 0x09, 0x30, 0x09, 0x31, 0x81, 0x02, 0xC0,
    0x09, 0x01, 0xA1, 0x00, 0x09, 0x32, 0x09, 0x35, 0x81, 0x02, 0xC0,
    0x05, 0x02, 0x26, 0xFF, 0x03, 0x95, 0x01,
    0x09, 0xC5, 0x75, 0x0A, 0x81, 0x02, 0x75, 0x06, 0x81, 0x03,
    0x09, 0xC4, 0x75, 0x0A, 0x81, 0x02, 0x75, 0x06, 0x81, 0x03,
    0x05, 0x01, 0x09, 0x39, 0x15, 0x01, 0x25, 0x08, 0x35, 0x00, 0x46, 0x3B, 0x01, 0x65, 0x14,
    0x75, 0x04, 0x81, 0x42, 0x81, 0x03, 0x45, 0x00, 0x65, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x0F, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x0F, 0x81, 0x02, 0x95, 0x01, 0x81, 0x03,
    0x05, 0x0C, 0x0A, 0x24, 0x02, 0x81, 0x02, 0x75, 0x07, 0x81, 0x03,
    0x05, 0x0F, 0x09, 0x21, 0x85, 0x03, 0xA1, 0x02,
    0x09, 0x97, 0x26, 0xFF, 0x00, 0x75, 0x08, 0x95, 0x08, 0x91, 0x02, 0xC0,
    0xC0,
};

bool XonePad::init() {
    if (!super::init()) return false;
    ivars = IONewZero(XonePad_IVars, 1);
    return ivars != nullptr;
}

void XonePad::free() {
    if (ivars) {
        OSSafeReleaseNULL(ivars->dongle);
        IOSafeDeleteNULL(ivars, XonePad_IVars, 1);
    }
    super::free();
}

void XonePad::SetWcid(uint8_t wcid) {
    if (ivars) ivars->wcid = wcid;
}

bool XonePad::handleStart(IOService *provider) {
    ivars->dongle = OSDynamicCast(XoneDongle, provider);
    if (!ivars->dongle) return false;
    ivars->dongle->retain();
    if (!super::handleStart(provider)) {
        OSSafeReleaseNULL(ivars->dongle);
        return false;
    }
    return true;
}

kern_return_t IMPL(XonePad, Stop) {
    OSSafeReleaseNULL(ivars->dongle);
    return Stop(provider, SUPERDISPATCH);
}

OSDictionary *XonePad::newDeviceDescription() {
    auto description = OSDictionary::withCapacity(12);
    if (!description) return nullptr;
    OSDictionarySetUInt64Value(description, "VendorID", 0x045E);
    OSDictionarySetUInt64Value(description, "ProductID", 0x02FD);
    OSDictionarySetUInt64Value(description, "VersionNumber", 0x0903);
    uint64_t regID = 0;
    GetRegistryEntryID(&regID);
    uint32_t loc = 0x0E000000U | static_cast<uint32_t>(regID & 0xFFFFFFU);
    OSDictionarySetUInt64Value(description, "LocationID", loc);
    OSDictionarySetStringValue(description, "Manufacturer", "Microsoft");
    OSDictionarySetStringValue(description, "Product", "Xbox Wireless Controller");
    OSDictionarySetStringValue(description, "Transport", "Bluetooth");
    char serial[24] = {};
    if (ivars->dongle && ivars->dongle->CopyPendingSerial(serial, sizeof(serial))) {
        OSDictionarySetStringValue(description, "SerialNumber", serial);
    }
    OSDictionarySetValue(description, "RegisterService", kOSBooleanTrue);
    return description;
}

OSData *XonePad::newReportDescriptor() {
    return OSData::withBytes(kDescriptor, sizeof(kDescriptor));
}

kern_return_t XonePad::setReport(IOMemoryDescriptor *report, IOHIDReportType reportType,
                                 IOOptionBits options, uint32_t completionTimeout,
                                 OSAction *action) {
    if (reportType != kIOHIDReportTypeOutput) return kIOReturnUnsupported;
    if (!report || !ivars->dongle || ivars->wcid == 0) return kIOReturnBadArgument;

    uint64_t total = 0;
    kern_return_t ret = report->GetLength(&total);
    if (ret != kIOReturnSuccess) return ret;
    if (total < 6 || total > 64) return kIOReturnUnsupported;

    IOMemoryMap *map = nullptr;
    ret = report->CreateMapping(kIOMemoryMapReadOnly, 0, 0, total, 0, &map);
    if (ret != kIOReturnSuccess || !map) return ret != kIOReturnSuccess ? ret : kIOReturnNoMemory;

    uint64_t length = map->GetLength();
    const auto *bytes = reinterpret_cast<const uint8_t *>(map->GetAddress());
    gip::RumblePacket rumble = {};
    if (bytes && gip::translateRumble(bytes, length, &rumble)) {
        ivars->dongle->SendRumble(ivars->wcid, rumble.motors, rumble.leftTrigger,
                                  rumble.rightTrigger, rumble.left, rumble.right,
                                  rumble.duration, rumble.delay, rumble.repeat);
    } else {
        ret = kIOReturnUnsupported;
    }
    OSSafeReleaseNULL(map);
    if (ret == kIOReturnSuccess && action) {
        CompleteReport(action, ret, static_cast<uint32_t>(length));
    }
    return ret;
}
