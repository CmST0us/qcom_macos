// SPDX-License-Identifier: BSD-2-Clause-Patent
// A virtual keyboard and an absolute pointing device for the Q8B console.
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern void qcom_macos_input_static_init() __asm__("__GLOBAL__sub_I_QcomMacosInput.cpp");
extern unsigned native_ufs_store_mode();
}

namespace {
// HID page 7, eight modifier bits, one reserved byte and six key usages.
constexpr uint8_t keyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01,
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01,
    0x19, 0x00, 0x29, 0x65, 0x25, 0x65, 0x95, 0x06, 0x81, 0x00, 0xc0,
};
// Three buttons, two absolute axes in [0, 32767] and a relative wheel.
constexpr uint8_t pointerDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x03, 0x81, 0x02, 0x75, 0x05, 0x95, 0x01, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x26, 0xff, 0x7f,
    0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0xc0, 0xc0,
};
}

static_assert(sizeof(IOHIDDevice) == 0xd0, "IOHIDFamily 26C5035r layout");
class QcomMacosInput : public IOHIDDevice {
    OSDeclareDefaultStructors(QcomMacosInput)

public:
    bool pointing = false;

    OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
    OSString *newManufacturerString() const override { return OSString::withCString("Q8B"); }
    OSString *newProductString() const override {
        return OSString::withCString(pointing ? "Q8B Console Pointer" : "Q8B Console Keyboard");
    }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x1209, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(pointing ? 0x8b02 : 0x8b01, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(pointing ? 0x51380002 : 0x51380001, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(kHIDPage_GenericDesktop, 32); }
    OSNumber *newPrimaryUsageNumber() const override {
        return OSNumber::withNumber(pointing ? kHIDUsage_GD_Mouse : kHIDUsage_GD_Keyboard, 32);
    }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        const auto *bytes = pointing ? pointerDescriptor : keyboardDescriptor;
        size_t size = pointing ? sizeof pointerDescriptor : sizeof keyboardDescriptor;
        *out = IOBufferMemoryDescriptor::withBytes(bytes, size, kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    IOReturn submit(const uint8_t *bytes, unsigned length) {
        if (!bytes || length != (pointing ? 6u : 8u)) return kIOReturnBadArgument;
        auto *buffer = IOBufferMemoryDescriptor::withBytes(bytes, length, kIODirectionIn);
        if (!buffer) return kIOReturnNoMemory;
        IOReturn result = handleReport(buffer, kIOHIDReportTypeInput, 0);
        buffer->release();
        return result;
    }
};
OSDefineMetaClassAndStructors(QcomMacosInput, IOHIDDevice)

namespace {
QcomMacosInput *keyboard, *pointer;
unsigned mode, phase;
unsigned reports, errors;
IOReturn status;

QcomMacosInput *publish(IOService *provider, bool pointing) {
    auto *device = OSTypeAlloc(QcomMacosInput);
    if (!device) return nullptr;
    device->pointing = pointing;
    if (device->init() && device->setProperty("HIDDefaultBehavior", true) && device->attach(provider)) {
        if (device->start(provider)) return device;
        device->detach(provider);
    }
    device->release();
    return nullptr;
}

void worker(void *, wait_result_t) {
    status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    if (!status) {
        OSDictionary *match = IOService::serviceMatching("IOHIDResource");
        IOService *resource = match ? IOService::waitForMatchingService(match, 5000000000ULL) : nullptr;
        OSSafeReleaseNULL(match);
        if (resource) {
            void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
            if (handle) {
                qcom_macos_input_static_init();
                status = OSMetaClass::postModLoad(handle);
                if (!status) {
                    keyboard = publish(resource, false);
                    pointer = publish(resource, true);
                    if (!keyboard || !pointer) status = kIOReturnNotReady;
                }
            } else status = kIOReturnNoResources;
            resource->release();
        } else status = kIOReturnNotFound;
    }
    IOLog("[Q8B] HID keyboard=%d pointer=%d status=%x\n", !!keyboard, !!pointer, status);
    __atomic_store_n(&phase, 2u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
}

extern "C" void qcom_macos_input_init() {
    unsigned requested = 0;
    if (!PE_parse_boot_argn("q8b-hid", &requested, sizeof requested) || !requested || requested > 3) return;
    if (requested == 3 && native_ufs_store_mode() != 0) return;
    unsigned expected = 0;
    if (!__atomic_compare_exchange_n(&phase, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    mode = requested;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) thread_deallocate(thread);
    else {
        status = kIOReturnNoResources;
        __atomic_store_n(&phase, 2u, __ATOMIC_RELEASE);
    }
}

static IOReturn sendReport(QcomMacosInput *device, const uint8_t *bytes, unsigned length) {
    __atomic_fetch_add(&reports, 1u, __ATOMIC_RELAXED);
    IOReturn rc = device->submit(bytes, length);
    if (rc) {
        __atomic_fetch_add(&errors, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&status, rc, __ATOMIC_RELAXED);
    }
    return rc;
}

// A console uses mode 1 exclusively. The other modes have a diagnostic
// producer and cannot accept external reports during the same boot.
extern "C" int qcom_macos_input_report(bool mouse, const uint8_t *bytes) {
    if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2 || mode != 1 || !keyboard || !pointer)
        return kIOReturnNotReady;
    return sendReport(mouse ? pointer : keyboard, bytes, mouse ? 6 : 8);
}

// Diagnostic boots position the pointer once. Only the RAM-only setup
// experiment can advance the language chooser from the welcome screen.
extern "C" void qcom_macos_input_tick(unsigned now, int chooser) {
    if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2 || mode < 2 || now < 48 || !keyboard || !pointer) return;
    const uint8_t keys[8] = {};
    if (!reports) {
        const uint8_t position[6] = {0, 0, 0x30, 0, 0x40, 0};
        sendReport(keyboard, keys, sizeof keys);
        sendReport(pointer, position, sizeof position);
        return;
    }
    if (mode == 3 && !errors && reports == 2 && now >= 70 && chooser > 1) {
        const uint8_t enter[8] = {0, 0, 0x28};
        sendReport(keyboard, enter, sizeof enter);
        sendReport(keyboard, keys, sizeof keys);
    }
}

extern "C" unsigned qcom_macos_input_status(char *row, unsigned cap) {
    if (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) != 2) return 0;
    return (unsigned)snprintf(row, cap,
        "[q8b-hid] keyboard=%d pointer=%d open=%d/%d reports=%u errors=%u status=%x",
        !!keyboard, !!pointer, keyboard && keyboard->isOpen(), pointer && pointer->isOpen(),
        __atomic_load_n(&reports, __ATOMIC_RELAXED), __atomic_load_n(&errors, __ATOMIC_RELAXED),
        __atomic_load_n(&status, __ATOMIC_RELAXED));
}
