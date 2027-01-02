// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#ifdef __cplusplus
class IOService;
extern "C" {
#else
#include <stdbool.h>
typedef struct IOService IOService;
#endif

enum {
    kRadxaQ8BUsbDeviceOffset = 0xc000,
    kRadxaQ8BUsbDeviceSize = 0x1950,
};

// Sleepable connector worker only, outside IOKit gates. Load the prelinked
// AppleUSBXDCI class before registering its board subclass, once per boot.
bool radxa_q8b_usb_device_init(void);

// index 0/1 corresponds to radxaUsbC[]. The dedicated, powered provider
// supplies memory[0] at core + Offset, level interrupt 0 and coherent DMA.
// The manager owns PRTCAP, the PHYs and VBUS. Set maximum-speed to the
// OSString "high-speed" for UTMI-only routes (including four-lane DP).
// Otherwise omit it for the core maximum, or specify "super-speed" or
// "super-speed-plus". The native driver uses the first byte of bus-number.
// Supply the assigned USB vendor-id and product-id (32-bit OSData) and
// manufacturer-string and product-string (NUL-terminated OSData) directly
// on the provider. Keep them stable until stop. Missing data fails closed.
// A retained controller means the native family started. The system supplies
// its standardBringup (AppleUSBMux only) configuration asynchronously.
// With an incompatible effective descriptor, the controller stays off bus.
IOService *radxa_q8b_usb_device_start(IOService *provider, unsigned index);

// Success consumes the returned reference. On failure keep the same handle,
// provider, clocks, IRQ route, DMA and PHY alive and retry before remuxing.
bool radxa_q8b_usb_device_stop(IOService *device);

#ifdef __cplusplus
}
#endif
