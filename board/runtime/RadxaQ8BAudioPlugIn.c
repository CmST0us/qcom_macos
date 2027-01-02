// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Radxa Q8B HDMI and USB-C HAL output, adapted from UniXNU-sheng/hal/ShengAudioPlugIn.c.
// CFPlugIn factory 7D6CF329-46EA-4C19-92F7-A644F1925D2F → RadxaQ8BAudioFactory.
#include <CoreAudio/AudioHardware.h>
#include <CoreAudio/AudioServerPlugIn.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "../package/RadxaQ8BAudioRing.h"
#include "../../third_party/UniXNU-sheng/hal/ShengAudioVolume.h"

enum { kPlugIn = kAudioObjectPlugInObject, kDevice, kStream, kVolume, kMute, kDataSource };
enum { kTicksPerFrame = 500 };
#define QCOM_MACOS_BUNDLE "org.unixnu.RadxaQ8B.audio"
#define QCOM_MACOS_UID QCOM_MACOS_BUNDLE ".output"
#define GLOBAL(selector) { selector, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain }
#define OUTPUT(selector) { selector, kAudioObjectPropertyScopeOutput, kAudioObjectPropertyElementMain }

// The two mappings live together for the lifetime of the driver. Publish the
// control pointer last so real-time readers never see a partially mapped ring.
static pthread_mutex_t gLock = PTHREAD_MUTEX_INITIALIZER;
static ULONG gRefs;
static AudioServerPlugInHostRef gHost;
static dispatch_source_t gMonitor;
static UInt32 gPublished;
static io_connect_t gConnection;
static _Atomic(ShengAudioControl *) gControl;
static RadxaQ8BAudioSlot *gRing;
static ShengAudioDiag *gDiag;
static atomic_uint gUsers;
static _Atomic(uint64_t) gOrigin, gSeed;
static atomic_bool gActive = true, gMuted;
static _Atomic(Float32) gVolume = 1.0f, gGain = 1.0f;

// connectService runs once a second until the kernel endpoint is ready.
// Record transitions only, outside the real-time callbacks.
static void connectionStatus(unsigned stage, kern_return_t error) {
    static unsigned previousStage;
    static kern_return_t previousError;
    if (stage == previousStage && error == previousError) return;
    previousStage = stage;
    previousError = error;
    os_log(OS_LOG_DEFAULT, "RadxaQ8BAudio connect stage=%{public}u kr=%{public}x", stage, error);
}

static UInt32 endpointState(const ShengAudioControl *control) {
    if (!control) return 0;
    UInt32 state = __atomic_load_n(&control->state, __ATOMIC_ACQUIRE);
    if (!(state & ShengAudioOutputReady)) return 0;
    UInt32 mask = ShengAudioOutputReady | RadxaQ8BAudioOnline | RadxaQ8BAudioRoutes;
#ifdef QCOM_MACOS_DISPLAY_AUDIO
    if (!(state & RadxaQ8BAudioOnline) || !(state & RadxaQ8BAudioRoutes)) return 0;
    mask |= RadxaQ8BAudioSelection;
#endif
    return state & mask;
}

static void unmap(io_connect_t connection, UInt32 type, void *address) {
    if (address)
        IOConnectUnmapMemory64(connection, type, mach_task_self(), (mach_vm_address_t)address);
}

static void *mapMemory(io_connect_t connection, UInt32 type, mach_vm_size_t *bytes) {
    mach_vm_address_t address = 0;
    *bytes = 0;
    kern_return_t result = IOConnectMapMemory64(connection, type, mach_task_self(), &address,
                                                 bytes, kIOMapAnywhere);
    if (result != KERN_SUCCESS) {
        connectionStatus(3 + type, result);
        return NULL;
    }
    return (void *)address;
}

static bool validControl(const ShengAudioControl *c) {
    return __atomic_load_n(&c->magic, __ATOMIC_ACQUIRE) == SHENG_AUDIO_MAGIC &&
           c->version == RADXA_Q8B_AUDIO_RING_VERSION && c->rate == SHENG_AUDIO_RATE &&
           c->out_channels == SHENG_AUDIO_OUT_CHANNELS && c->in_channels == 0 &&
           c->ticks_per_frame_q32 == ((uint64_t)kTicksPerFrame << 32) &&
           c->period_frames && c->period_frames <= c->ring_frames &&
           c->ring_frames == SHENG_AUDIO_RING_FRAMES && c->lead_frames < c->ring_frames &&
           c->zero_period_frames >= 10923 && c->zero_period_frames <= c->ring_frames &&
           c->zero_period_frames > c->lead_frames;
}

static void connectService(void) {
    if (gControl) return;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RadxaQ8BAudio"));
    if (!service) {
        connectionStatus(1, kIOReturnNotFound);
        return;
    }
    io_connect_t connection = IO_OBJECT_NULL;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) {
        connectionStatus(2, result);
        return;
    }

    mach_vm_size_t controlBytes, ringBytes;
    ShengAudioControl *c = mapMemory(connection, ShengAudioMemoryControl, &controlBytes);
    if (c && controlBytes >= sizeof(*c) && validControl(c)) {
        RadxaQ8BAudioSlot *ring = mapMemory(connection, ShengAudioMemoryOutput, &ringBytes);
        if (ring && ringBytes >= c->ring_frames * sizeof(*ring)) {
            gConnection = connection;
            gRing = ring;
            if (controlBytes >= SHENG_AUDIO_DIAG_OFFSET + sizeof(*gDiag)) {
                gDiag = (ShengAudioDiag *)((uint8_t *)c + SHENG_AUDIO_DIAG_OFFSET);
                __atomic_fetch_add(&gDiag->loads, 1, __ATOMIC_RELAXED);
                gDiag->volume_milli = (UInt32)(gVolume * 1000);
            }
            gControl = c;
            connectionStatus(5, KERN_SUCCESS);
            return;
        }
        if (ring) connectionStatus(4, kIOReturnUnderrun);
        unmap(connection, ShengAudioMemoryOutput, ring);
    } else if (c) {
        connectionStatus(3, kIOReturnBadArgument);
    }
    unmap(connection, ShengAudioMemoryControl, c);
    IOServiceClose(connection);
}

static kern_return_t command(UInt32 selector) {
    return IOConnectCallScalarMethod(gConnection, selector, NULL, 0, NULL, NULL);
}

static ULONG Release(void *self);

// The service can appear after coreaudiod. A display route can also change
// independently of the endpoint. Notify outside gLock: the host may reenter.
static void monitor(void *context) {
    (void)context;
    pthread_mutex_lock(&gLock);
    AudioServerPlugInHostRef host = gHost;
    if (host) connectService();
    UInt32 state = endpointState(gControl);
    UInt32 changed = state ^ gPublished;
    gPublished = state;
    if (host && changed) ++gRefs; // Keep the driver alive through host callbacks.
    pthread_mutex_unlock(&gLock);
    if (!host || !changed) return;

    if (changed & ShengAudioOutputReady) {
        const AudioObjectPropertyAddress list[] = {
            GLOBAL(kAudioPlugInPropertyDeviceList), GLOBAL(kAudioObjectPropertyOwnedObjects)
        };
        if (!state) {
            const AudioObjectPropertyAddress alive = GLOBAL(kAudioDevicePropertyDeviceIsAlive);
            host->PropertiesChanged(host, kDevice, 1, &alive);
        }
        if (host->PropertiesChanged(host, kPlugIn, 2, list)) {
            pthread_mutex_lock(&gLock);
            if (gHost == host && gPublished == state) gPublished ^= changed;
            pthread_mutex_unlock(&gLock);
        }
    } else {
        const AudioObjectPropertyAddress device[] = {
            GLOBAL(kAudioObjectPropertyName), GLOBAL(kAudioObjectPropertyModelName),
            GLOBAL(kAudioDevicePropertyTransportType),
#ifdef QCOM_MACOS_DISPLAY_AUDIO
            OUTPUT(kAudioDevicePropertyDataSource), OUTPUT(kAudioDevicePropertyDataSources)
#endif
        };
        const AudioObjectPropertyAddress stream[] = {
            GLOBAL(kAudioObjectPropertyName), GLOBAL(kAudioStreamPropertyTerminalType)
        };
        UInt32 deviceCount = 3;
#ifdef QCOM_MACOS_DISPLAY_AUDIO
        const AudioObjectPropertyAddress source[] = {
            GLOBAL(kAudioSelectorControlPropertyCurrentItem), GLOBAL(kAudioSelectorControlPropertyAvailableItems)
        };
        UInt32 count = changed & RadxaQ8BAudioRoutes ? 2 : 1;
        host->PropertiesChanged(host, kDataSource, count, source);
        deviceCount += count;
#endif
        host->PropertiesChanged(host, kDevice, deviceCount, device);
        host->PropertiesChanged(host, kStream, 2, stream);
    }
    Release(NULL);
}

static OSStatus Initialize(AudioServerPlugInDriverRef driver, AudioServerPlugInHostRef host) {
    (void)driver;
    os_log(OS_LOG_DEFAULT, "RadxaQ8BAudio Initialize");
    if (!host || !host->PropertiesChanged) return kAudioHardwareIllegalOperationError;
    pthread_mutex_lock(&gLock);
    if (!gMonitor) {
        gMonitor = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                          dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        if (!gMonitor) {
            pthread_mutex_unlock(&gLock);
            return kAudioHardwareUnspecifiedError;
        }
        dispatch_source_set_event_handler_f(gMonitor, monitor);
        dispatch_source_set_timer(gMonitor, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC),
                                  NSEC_PER_SEC, NSEC_PER_SEC / 10);
        dispatch_resume(gMonitor);
    }
    gHost = host;
    connectService();
    gPublished = endpointState(gControl);
    pthread_mutex_unlock(&gLock);
    return 0;
}

static ULONG AddRef(void *self) {
    (void)self;
    pthread_mutex_lock(&gLock);
    ULONG refs = ++gRefs;
    pthread_mutex_unlock(&gLock);
    return refs;
}

static ULONG Release(void *self) {
    (void)self;
    pthread_mutex_lock(&gLock);
    if (gRefs && --gRefs == 0) {
        gHost = NULL;
        if (gMonitor) {
            dispatch_source_cancel(gMonitor);
            dispatch_release(gMonitor);
            gMonitor = NULL;
        }
        ShengAudioControl *c = atomic_exchange(&gControl, NULL);
        if (c) {
            if (atomic_exchange(&gUsers, 0)) command(ShengAudioStopOutput);
            unmap(gConnection, ShengAudioMemoryOutput, gRing);
            unmap(gConnection, ShengAudioMemoryControl, c);
            IOServiceClose(gConnection);
            gConnection = IO_OBJECT_NULL;
            gRing = NULL;
            gDiag = NULL;
            gOrigin = 0;
        }
    }
    ULONG refs = gRefs;
    pthread_mutex_unlock(&gLock);
    return refs;
}

// Keep HAL's mix buffer in native interleaved float, as in the sheng HAL.
// Only WriteMix converts to the service's interleaved signed 16-bit ring.
static const AudioStreamBasicDescription kFormat = {
    .mSampleRate = SHENG_AUDIO_RATE, .mFormatID = kAudioFormatLinearPCM,
    .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
    .mBytesPerPacket = 2 * sizeof(Float32), .mFramesPerPacket = 1,
    .mBytesPerFrame = 2 * sizeof(Float32), .mChannelsPerFrame = 2, .mBitsPerChannel = 32
};

static UInt32 zeroPeriod(const ShengAudioControl *c) {
    return c ? c->zero_period_frames : SHENG_AUDIO_RING_FRAMES;
}

static const struct { AudioClassID base, type; AudioObjectID owner; } kObjects[] = {
    [kPlugIn] = { kAudioObjectClassID, kAudioPlugInClassID, kAudioObjectUnknown },
    [kDevice] = { kAudioObjectClassID, kAudioDeviceClassID, kPlugIn },
    [kStream] = { kAudioObjectClassID, kAudioStreamClassID, kDevice },
    [kVolume] = { kAudioLevelControlClassID, kAudioVolumeControlClassID, kDevice },
    [kMute]   = { kAudioBooleanControlClassID, kAudioMuteControlClassID, kDevice },
#ifdef QCOM_MACOS_DISPLAY_AUDIO
    [kDataSource] = { kAudioSelectorControlClassID, kAudioDataSourceControlClassID, kDevice }
#endif
};
enum { kObjectCount = sizeof(kObjects) / sizeof(kObjects[0]) };

// The same handler supplies HasProperty, size queries and reads. A size
// query never dereferences an in/out conversion value or a UID qualifier.
typedef struct { UInt32 capacity; UInt32 *written; void *data; } Reply;

static OSStatus put(Reply reply, const void *value, UInt32 bytes) {
    if (reply.capacity < bytes) return kAudioHardwareBadPropertySizeError;
    if (reply.data && bytes) memcpy(reply.data, value, bytes);
    *reply.written = bytes;
    return 0;
}

#define VALUE(type, ...) do { const type value = __VA_ARGS__; \
    return put(reply, &value, sizeof(value)); } while (0)

#ifdef QCOM_MACOS_DISPLAY_AUDIO
static OSStatus sourceList(UInt32 available, Reply reply) {
    UInt32 items[4] = { RadxaQ8BAudioSourceAuto };
    UInt32 count = 1;
    for (UInt32 bit = 1; bit <= RadxaQ8BAudioPortMask; bit <<= 1)
        if (available & bit) items[count++] = bit;
    if (count > reply.capacity / sizeof(UInt32)) count = reply.capacity / sizeof(UInt32);
    return put(reply, items, count * sizeof(UInt32));
}

static OSStatus sourceItem(UInt32 available, bool name, UInt32 size, const void *input, Reply reply) {
    if (!reply.data) return put(reply, NULL, name ? sizeof(CFStringRef) : sizeof(UInt32));
    UInt32 item;
    if (!input || size != sizeof(item)) return kAudioHardwareBadPropertySizeError;
    memcpy(&item, input, sizeof(item));
    if (!radxa_q8b_audio_source_available(item, available)) return kAudioHardwareIllegalOperationError;
    if (!name) VALUE(UInt32, 0);
    switch (item) {
        case RadxaQ8BAudioSourceAuto: VALUE(CFStringRef, CFSTR("Automatic"));
        case RadxaQ8BAudioSourceDP0: VALUE(CFStringRef, CFSTR("USB-C 0"));
        case RadxaQ8BAudioSourceDP1: VALUE(CFStringRef, CFSTR("USB-C 1"));
        case RadxaQ8BAudioSourceHDMI: VALUE(CFStringRef, CFSTR("HDMI"));
        default: return kAudioHardwareIllegalOperationError;
    }
}

// Device properties use an in/out translation. The control takes the ID as a qualifier.
static OSStatus translateSource(UInt32 available, bool name, Reply reply) {
    AudioValueTranslation translation;
    if (!reply.data) return put(reply, NULL, sizeof(translation));
    if (reply.capacity < sizeof(translation)) return kAudioHardwareBadPropertySizeError;
    memcpy(&translation, reply.data, sizeof(translation));
    if (!translation.mOutputData) return kAudioHardwareBadPropertySizeError;
    Reply output = { translation.mOutputDataSize, &translation.mOutputDataSize, translation.mOutputData };
    OSStatus result = sourceItem(available, name, translation.mInputDataSize, translation.mInputData, output);
    return result ? result : put(reply, &translation, sizeof(translation));
}
#endif

static bool matchesClass(AudioObjectID object, UInt32 count, const AudioClassID *classes) {
    for (UInt32 i = 0; i < count; ++i) {
        AudioClassID type = classes[i];
        if (type == kAudioObjectClassIDWildcard || type == kAudioObjectClassID || type == kObjects[object].type ||
            type == kObjects[object].base || (type == kAudioControlClassID && object >= kVolume))
            return true;
    }
    return !count;
}

static OSStatus property(AudioObjectID object, const AudioObjectPropertyAddress *address,
                         UInt32 qualifierSize, const void *qualifier, Reply reply) {
    if (object < kPlugIn || object >= kObjectCount) return kAudioHardwareBadObjectError;
    if (!address || !reply.written) return kAudioHardwareIllegalOperationError;
    *reply.written = 0;
    const AudioObjectPropertySelector selector = address->mSelector;
    if (object != kDevice && address->mScope != kAudioObjectPropertyScopeGlobal)
        return kAudioHardwareUnknownPropertyError;
    bool input = address->mScope == kAudioObjectPropertyScopeInput;
    const ShengAudioControl *c = gControl;
    UInt32 state = endpointState(c);
    const UInt32 available = (state & RadxaQ8BAudioRoutes) >> RadxaQ8BAudioRouteShift;
    const UInt32 selected = (state & RadxaQ8BAudioSelection) >> RadxaQ8BAudioSelectionShift;
    const UInt32 routes = radxa_q8b_audio_output(selected, available);
    const bool dp = (routes & (RadxaQ8BAudioSourceDP0 | RadxaQ8BAudioSourceDP1)) != 0;
    const bool hdmi = (routes & RadxaQ8BAudioSourceHDMI) != 0;
    CFStringRef outputName = CFSTR("Radxa Q8B Display Audio");
    if (routes == RadxaQ8BAudioSourceDP0) outputName = CFSTR("Radxa Q8B USB-C 0");
    if (routes == RadxaQ8BAudioSourceDP1) outputName = CFSTR("Radxa Q8B USB-C 1");
    if (routes == RadxaQ8BAudioSourceHDMI) outputName = CFSTR("Radxa Q8B HDMI");
#ifndef QCOM_MACOS_DISPLAY_AUDIO
    if (!routes) outputName = CFSTR("Radxa Q8B Audio Test");
#endif
    if (address->mElement != kAudioObjectPropertyElementMain) {
        if ((object == kDevice || object == kStream) && !input &&
            selector == kAudioObjectPropertyElementName && address->mElement <= 2)
            VALUE(CFStringRef, address->mElement == 1 ? CFSTR("Left") : CFSTR("Right"));
        return kAudioHardwareUnknownPropertyError;
    }
    switch (selector) {
        case kAudioObjectPropertyBaseClass: VALUE(AudioClassID, kObjects[object].base);
        case kAudioObjectPropertyClass: VALUE(AudioClassID, kObjects[object].type);
        case kAudioObjectPropertyOwner: VALUE(AudioObjectID, kObjects[object].owner);
        case kAudioObjectPropertyManufacturer: VALUE(CFStringRef, CFSTR("UniXNU"));
        case kAudioObjectPropertyCustomPropertyInfoList: return 0;
        case kAudioObjectPropertyName:
            if (object == kPlugIn) VALUE(CFStringRef, CFSTR("Radxa Q8B Audio"));
            if (object == kVolume) VALUE(CFStringRef, CFSTR("Volume"));
            if (object == kMute) VALUE(CFStringRef, CFSTR("Mute"));
            if (object == kDataSource) VALUE(CFStringRef, CFSTR("Output Data Source"));
            VALUE(CFStringRef, outputName);
        case kAudioObjectPropertyControlList:
        case kAudioObjectPropertyOwnedObjects: {
            const bool controls = selector == kAudioObjectPropertyControlList;
            if (controls && object != kDevice) break;
            if (controls) qualifierSize = 0;
            if (qualifierSize % sizeof(AudioClassID) || (qualifierSize && !qualifier))
                return kAudioHardwareBadPropertySizeError;
            AudioObjectID objects[kObjectCount];
            UInt32 count = 0;
            for (AudioObjectID id = controls ? kVolume : kDevice; id < kObjectCount; ++id) {
                if (kObjects[id].owner != object || (id == kDevice && !state) || input) continue;
                if (matchesClass(id, qualifierSize / sizeof(AudioClassID), qualifier) &&
                    count < reply.capacity / sizeof(AudioObjectID)) objects[count++] = id;
            }
            return put(reply, objects, count * sizeof(AudioObjectID));
        }
    }
    if (object == kPlugIn) {
        switch (selector) {
            case kAudioPlugInPropertyBundleID: VALUE(CFStringRef, CFSTR(QCOM_MACOS_BUNDLE));
            case kAudioPlugInPropertyResourceBundle: VALUE(CFStringRef, CFSTR(""));
            case kAudioPlugInPropertyBoxList:
            case kAudioPlugInPropertyClockDeviceList: return 0;
            case kAudioPlugInPropertyDeviceList:
                if (!state || reply.capacity < sizeof(AudioObjectID)) return 0;
                VALUE(AudioObjectID, kDevice);
            case kAudioPlugInPropertyTranslateUIDToDevice: {
                CFStringRef uid = NULL;
                if (reply.data && qualifier && qualifierSize == sizeof(uid))
                    memcpy(&uid, qualifier, sizeof(uid));
                VALUE(AudioObjectID, state && uid && CFEqual(uid, CFSTR(QCOM_MACOS_UID)) ? kDevice : kAudioObjectUnknown);
            }
        }
    }
    if (object == kDevice) {
#ifdef QCOM_MACOS_DISPLAY_AUDIO
        if (address->mScope == kAudioObjectPropertyScopeOutput) {
            switch (selector) {
                case kAudioDevicePropertyDataSource: VALUE(UInt32, selected);
                case kAudioDevicePropertyDataSources: return sourceList(available, reply);
                case kAudioDevicePropertyDataSourceNameForIDCFString: return translateSource(available, true, reply);
                case kAudioDevicePropertyDataSourceKindForID: return translateSource(available, false, reply);
            }
        }
#endif
        switch (selector) {
            case kAudioDevicePropertyDeviceUID: VALUE(CFStringRef, CFSTR(QCOM_MACOS_UID));
            case kAudioDevicePropertyModelUID: VALUE(CFStringRef, CFSTR(QCOM_MACOS_BUNDLE ".model"));
            case kAudioObjectPropertyModelName: VALUE(CFStringRef, outputName);
            case kAudioDevicePropertyTransportType:
                if (dp) VALUE(UInt32, kAudioDeviceTransportTypeDisplayPort);
                VALUE(UInt32, hdmi ? kAudioDeviceTransportTypeHDMI : kAudioDeviceTransportTypeVirtual);
            case kAudioDevicePropertyRelatedDevices: VALUE(AudioObjectID, kDevice);
            case kAudioDevicePropertyIsHidden:
            case kAudioDevicePropertyClockDomain: VALUE(UInt32, 0);
            case kAudioDevicePropertyDeviceIsAlive: VALUE(UInt32, state != 0);
            case kAudioDevicePropertyDeviceIsRunning: VALUE(UInt32, gUsers != 0);
            case kAudioDevicePropertyDeviceCanBeDefaultDevice:
            case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice: VALUE(UInt32, state && !input);
            case kAudioDevicePropertyClockIsStable: VALUE(UInt32, 1);
            case kAudioDevicePropertyClockAlgorithm: VALUE(UInt32, kAudioDeviceClockAlgorithmRaw);
            case kAudioDevicePropertyZeroTimeStampPeriod: VALUE(UInt32, zeroPeriod(c));
            case kAudioDevicePropertySafetyOffset: VALUE(UInt32, c && !input ? c->lead_frames : 0);
            case kAudioDevicePropertyLatency: VALUE(UInt32, c && !input ? c->period_frames : 0);
            case kAudioDevicePropertyNominalSampleRate: VALUE(Float64, SHENG_AUDIO_RATE);
            case kAudioDevicePropertyAvailableNominalSampleRates:
                VALUE(AudioValueRange, { SHENG_AUDIO_RATE, SHENG_AUDIO_RATE });
            case kAudioDevicePropertyStreams:
                if (input || reply.capacity < sizeof(AudioObjectID)) return 0;
                VALUE(AudioObjectID, kStream);
            case kAudioDevicePropertyStreamConfiguration: {
                const AudioBufferList buffers = { input ? 0u : 1u, {{ 2, 0, NULL }} };
                return put(reply, &buffers, input ? offsetof(AudioBufferList, mBuffers) : sizeof(buffers));
            }
            case kAudioDevicePropertyPreferredChannelsForStereo: {
                if (input) break;
                const UInt32 channels[] = { 1, 2 };
                return put(reply, channels, sizeof(channels));
            }
            case kAudioDevicePropertyPreferredChannelLayout: {
                if (input) break;
                const struct {
                    AudioChannelLayoutTag tag;
                    AudioChannelBitmap bitmap;
                    UInt32 count;
                    AudioChannelDescription channels[2];
                } layout = { kAudioChannelLayoutTag_UseChannelDescriptions, 0, 2,
                             {{ .mChannelLabel = kAudioChannelLabel_Left },
                              { .mChannelLabel = kAudioChannelLabel_Right }} };
                return put(reply, &layout, sizeof(layout));
            }
        }
    }
    if (object == kStream) {
        switch (selector) {
            case kAudioStreamPropertyIsActive: VALUE(UInt32, gActive);
            case kAudioStreamPropertyDirection:
            case kAudioStreamPropertyLatency: VALUE(UInt32, 0);
            case kAudioStreamPropertyStartingChannel: VALUE(UInt32, 1);
            case kAudioStreamPropertyTerminalType:
                if (dp) VALUE(UInt32, kAudioStreamTerminalTypeDisplayPort);
                VALUE(UInt32, hdmi ? kAudioStreamTerminalTypeHDMI : kAudioStreamTerminalTypeUnknown);
            case kAudioStreamPropertyPhysicalFormat:
            case kAudioStreamPropertyVirtualFormat: VALUE(AudioStreamBasicDescription, kFormat);
            case kAudioStreamPropertyAvailablePhysicalFormats:
            case kAudioStreamPropertyAvailableVirtualFormats:
                VALUE(AudioStreamRangedDescription, { kFormat, { SHENG_AUDIO_RATE, SHENG_AUDIO_RATE } });
        }
    }
    if (object >= kVolume) {
        if (selector == kAudioControlPropertyScope) VALUE(UInt32, kAudioObjectPropertyScopeOutput);
        if (selector == kAudioControlPropertyElement) VALUE(UInt32, kAudioObjectPropertyElementMain);
        if (object == kMute && selector == kAudioBooleanControlPropertyValue) VALUE(UInt32, gMuted);
    }
#ifdef QCOM_MACOS_DISPLAY_AUDIO
    if (object == kDataSource) {
        switch (selector) {
            case kAudioSelectorControlPropertyCurrentItem: VALUE(UInt32, selected);
            case kAudioSelectorControlPropertyAvailableItems: return sourceList(available, reply);
            case kAudioSelectorControlPropertyItemName:
            case kAudioSelectorControlPropertyItemKind:
                return sourceItem(available, selector == kAudioSelectorControlPropertyItemName,
                                  qualifierSize, qualifier, reply);
        }
    }
#endif
    if (object == kVolume) {
        switch (selector) {
            case kAudioLevelControlPropertyScalarValue: VALUE(Float32, gVolume);
            case kAudioLevelControlPropertyDecibelValue: VALUE(Float32, sheng_volume_to_db(gVolume));
            case kAudioLevelControlPropertyDecibelRange: VALUE(AudioValueRange, { SHENG_VOLUME_MIN_DB, 0 });
            case kAudioLevelControlPropertyConvertScalarToDecibels:
            case kAudioLevelControlPropertyConvertDecibelsToScalar: {
                Float32 v = 0;
                if (reply.data && reply.capacity >= sizeof(v)) memcpy(&v, reply.data, sizeof(v));
                VALUE(Float32, selector == kAudioLevelControlPropertyConvertScalarToDecibels
                               ? sheng_volume_to_db(v) : sheng_volume_to_scalar(v));
            }
        }
    }
    return kAudioHardwareUnknownPropertyError;
}

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                                    const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                    const void *qualifier, UInt32 *size) {
    (void)driver;
    (void)pid;
    return property(object, address, qualifierSize, qualifier, (Reply){ UINT32_MAX, size, NULL });
}

static Boolean HasProperty(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                           const AudioObjectPropertyAddress *address) {
    UInt32 size;
    return GetPropertyDataSize(driver, object, pid, address, 0, NULL, &size) == 0;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                                const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                const void *qualifier, UInt32 capacity, UInt32 *size, void *data) {
    (void)driver;
    (void)pid;
    if (!data && capacity) return kAudioHardwareIllegalOperationError;
    return property(object, address, qualifierSize, qualifier, (Reply){ capacity, size, data });
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                                   const AudioObjectPropertyAddress *address, Boolean *settable) {
    if (!settable) return kAudioHardwareIllegalOperationError;
    UInt32 size;
    OSStatus result = GetPropertyDataSize(driver, object, pid, address, 0, NULL, &size);
    if (result) return result;
    AudioObjectPropertySelector s = address->mSelector;
    *settable = (object == kDevice && s == kAudioDevicePropertyNominalSampleRate) ||
#ifdef QCOM_MACOS_DISPLAY_AUDIO
                (object == kDevice && s == kAudioDevicePropertyDataSource) ||
                (object == kDataSource && s == kAudioSelectorControlPropertyCurrentItem) ||
#endif
                (object == kStream && (s == kAudioStreamPropertyIsActive ||
                  s == kAudioStreamPropertyPhysicalFormat || s == kAudioStreamPropertyVirtualFormat)) ||
                (object == kMute && s == kAudioBooleanControlPropertyValue) ||
                (object == kVolume && (s == kAudioLevelControlPropertyScalarValue ||
                                       s == kAudioLevelControlPropertyDecibelValue));
    return 0;
}

#ifdef QCOM_MACOS_DISPLAY_AUDIO
static OSStatus selectSource(UInt32 item) {
    pthread_mutex_lock(&gLock);
    const UInt32 state = endpointState(gControl);
    const UInt32 available = (state & RadxaQ8BAudioRoutes) >> RadxaQ8BAudioRouteShift;
    const UInt32 selected = (state & RadxaQ8BAudioSelection) >> RadxaQ8BAudioSelectionShift;
    OSStatus result = 0;
    if (!state) {
        result = kAudioHardwareNotReadyError;
    } else if (!radxa_q8b_audio_source_available(item, available)) {
        result = kAudioHardwareIllegalOperationError;
    } else if (selected != item) {
        const uint64_t source = item;
        if (IOConnectCallScalarMethod(gConnection, RadxaQ8BAudioSelectOutput, &source, 1, NULL, NULL) != KERN_SUCCESS)
            result = kAudioHardwareNotReadyError;
    }
    pthread_mutex_unlock(&gLock);
    // Publish the kernel's snapshot immediately, using the same notifications as hotplug.
    if (!result) monitor(NULL);
    return result;
}
#endif

static OSStatus SetPropertyData(AudioServerPlugInDriverRef driver, AudioObjectID object, pid_t pid,
                                const AudioObjectPropertyAddress *address, UInt32 qualifierSize,
                                const void *qualifier, UInt32 size, const void *data) {
    (void)qualifierSize;
    (void)qualifier;
    Boolean settable;
    OSStatus result = IsPropertySettable(driver, object, pid, address, &settable);
    if (result) return result;
    if (!settable) return kAudioHardwareIllegalOperationError;
    if (!data) return kAudioHardwareBadPropertySizeError;
    const AudioObjectPropertySelector selector = address->mSelector;
#ifdef QCOM_MACOS_DISPLAY_AUDIO
    if (object == kDataSource || selector == kAudioDevicePropertyDataSource) {
        UInt32 item;
        if (size != sizeof(item)) return kAudioHardwareBadPropertySizeError;
        memcpy(&item, data, sizeof(item));
        return selectSource(item);
    }
#endif
    if (object == kDevice) {
        if (size != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        return *(const Float64 *)data == SHENG_AUDIO_RATE ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if (object == kStream && selector != kAudioStreamPropertyIsActive) {
        if (size != sizeof(kFormat)) return kAudioHardwareBadPropertySizeError;
        return memcmp(data, &kFormat, offsetof(AudioStreamBasicDescription, mReserved)) == 0
               ? 0 : kAudioDeviceUnsupportedFormatError;
    }
    if (size != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
    AudioObjectPropertyAddress changed[2] = { GLOBAL(selector) };
    UInt32 count = 0;
    pthread_mutex_lock(&gLock);
    if (object == kVolume) {
        Float32 v = *(const Float32 *)data;
        if (!isfinite(v)) {
            pthread_mutex_unlock(&gLock);
            return kAudioHardwareIllegalOperationError;
        }
        if (selector == kAudioLevelControlPropertyDecibelValue) v = sheng_volume_to_scalar(v);
        v = fminf(1, fmaxf(0, v));
        if (v != gVolume) {
            gVolume = v;
            gGain = v > 0 ? powf(10, sheng_volume_to_db(v) / 20) : 0;
            if (gDiag) {
                gDiag->volume_milli = (UInt32)(v * 1000);
                gDiag->volume_sets++;
            }
            changed[0].mSelector = kAudioLevelControlPropertyScalarValue;
            changed[1] = (AudioObjectPropertyAddress)GLOBAL(kAudioLevelControlPropertyDecibelValue);
            count = 2;
        }
    } else {
        bool enabled = *(const UInt32 *)data != 0;
        atomic_bool *flag = object == kMute ? &gMuted : &gActive;
        if (atomic_exchange(flag, enabled) != enabled) count = 1;
    }
    AudioServerPlugInHostRef host = gHost;
    pthread_mutex_unlock(&gLock);
    if (count && host) host->PropertiesChanged(host, object, count, changed);
    return 0;
}

// An odd sequence belongs to the service. Never spin on it in the IO thread.
static bool readAnchor(const ShengAudioControl *c, uint64_t *anchor, UInt32 *seq) {
    *seq = __atomic_load_n(&c->out_seq, __ATOMIC_ACQUIRE);
    if (*seq & 1) return false;
    *anchor = __atomic_load_n(&c->out_anchor_host, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return *seq == __atomic_load_n(&c->out_seq, __ATOMIC_RELAXED);
}

static OSStatus StartIO(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client) {
    (void)driver;
    (void)client;
    if (object != kDevice) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&gLock);
    OSStatus result = 0;
    ShengAudioControl *c = gControl;
    if (!endpointState(c) || gUsers == UINT32_MAX) {
        result = kAudioHardwareNotReadyError;
    } else if (!gUsers) {
        uint64_t anchor;
        UInt32 seq;
        if (!readAnchor(c, &anchor, &seq) || command(ShengAudioStartOutput) != KERN_SUCCESS) {
            result = kAudioHardwareNotRunningError;
        } else {
            // Start the timestamp grid at the current frame, while sample zero
            // always denotes the service's original mach_absolute_time anchor.
            uint64_t now = mach_absolute_time();
            gOrigin = now > anchor ? (now - anchor) / kTicksPerFrame : 0;
            gSeed++;
        }
    }
    if (!result) gUsers++;
    pthread_mutex_unlock(&gLock);
    return result;
}

static OSStatus StopIO(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client) {
    (void)driver;
    (void)client;
    if (object != kDevice) return kAudioHardwareBadDeviceError;
    pthread_mutex_lock(&gLock);
    OSStatus result = 0;
    if (gUsers == 1 && command(ShengAudioStopOutput) != KERN_SUCCESS)
        result = kAudioHardwareUnspecifiedError;
    else if (gUsers)
        --gUsers;
    pthread_mutex_unlock(&gLock);
    return result;
}

static OSStatus CA_REALTIME_API GetZeroTimeStamp(AudioServerPlugInDriverRef driver, AudioObjectID object,
                                                 UInt32 client, Float64 *sample, UInt64 *host, UInt64 *seed) {
    (void)driver;
    (void)client;
    if (object != kDevice) return kAudioHardwareBadDeviceError;
    if (!sample || !host || !seed) return kAudioHardwareIllegalOperationError;
    const ShengAudioControl *c = gControl;
    uint64_t anchor;
    UInt32 seq;
    if (!endpointState(c) || !readAnchor(c, &anchor, &seq)) return kAudioHardwareNotReadyError;
    const uint64_t now = mach_absolute_time();
    const uint64_t current = now > anchor ? (now - anchor) / kTicksPerFrame : 0;
    const uint64_t origin = gOrigin;
    const UInt32 period = zeroPeriod(c);
    const uint64_t frame = current > origin ? current - (current - origin) % period : origin;
    *sample = (Float64)frame;
    *host = anchor + frame * kTicksPerFrame;
    *seed = 1 + gSeed + seq / 2;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt32 client,
                                  UInt32 operation, Boolean *willDo, Boolean *inPlace) {
    (void)driver;
    (void)client;
    if (object != kDevice) return kAudioHardwareBadDeviceError;
    if (!willDo || !inPlace) return kAudioHardwareIllegalOperationError;
    *willDo = operation == kAudioServerPlugInIOOperationWriteMix;
    *inPlace = true;
    return 0;
}

static OSStatus CA_REALTIME_API ioBoundary(AudioServerPlugInDriverRef driver, AudioObjectID object,
                                           UInt32 client, UInt32 operation, UInt32 frames,
                                           const AudioServerPlugInIOCycleInfo *info) {
    (void)driver;
    (void)client;
    (void)operation;
    (void)frames;
    (void)info;
    return object == kDevice ? 0 : kAudioHardwareBadDeviceError;
}

// CoreAudio can deliver overlapping mixes from independent IO contexts.
// Commit a stereo pair atomically, preserving the other mix on silent writes.
static uint32_t mixFrame(uint32_t previous, Float32 left, Float32 right, uint32_t seed) {
    Float32 l = (int16_t)previous / 32767.0f;
    Float32 r = (int16_t)(previous >> 16) / 32767.0f;
    int16_t a = sheng_audio_quantize(l + left, seed, left != 0);
    int16_t b = sheng_audio_quantize(r + right, seed ^ 0x9e3779b9u, right != 0);
    return (uint16_t)a | ((uint32_t)(uint16_t)b << 16);
}

static OSStatus CA_REALTIME_API DoIOOperation(AudioServerPlugInDriverRef driver, AudioObjectID object,
                                              AudioObjectID stream, UInt32 client, UInt32 operation, UInt32 frames,
                                              const AudioServerPlugInIOCycleInfo *info, void *main, void *secondary) {
    (void)driver;
    (void)secondary;
    if (object != kDevice) return kAudioHardwareBadDeviceError;
    if (stream != kStream) return kAudioHardwareBadStreamError;
    if (operation != kAudioServerPlugInIOOperationWriteMix) return kAudioHardwareUnsupportedOperationError;
    ShengAudioControl *c = gControl;
    if (!gUsers || !endpointState(c)) return kAudioHardwareNotRunningError;
    if (!frames) return 0;
    if (!info || !main || frames > c->ring_frames) return kAudioHardwareIllegalOperationError;
    Float64 sample = info->mOutputTime.mSampleTime;
    if (!isfinite(sample) || sample < 0 || sample >= 0x1p53) return kAudioHardwareIllegalOperationError;
    const uint64_t start = (uint64_t)sample;
    const uint64_t end = start + frames;
    uint64_t anchor;
    UInt32 seq;
    if (!readAnchor(c, &anchor, &seq)) return kAudioHardwareNotReadyError;
    const uint64_t host = mach_absolute_time();
    const uint64_t now = host > anchor ? (host - anchor) / kTicksPerFrame : 0;
    const uint64_t consumed = __atomic_load_n(&c->out_consumed, __ATOMIC_ACQUIRE);
    const uint64_t cursor = now > consumed ? now : consumed;
    if (end > cursor + c->ring_frames) return kAudioHardwareIllegalOperationError;
    const uint64_t written = __atomic_load_n(&c->out_written, __ATOMIC_ACQUIRE);

    const Float32 *src = main;
    const Float32 gain = gActive && !gMuted ? gGain : 0;
    __atomic_store_n(&c->volume_gain_q24, (UInt32)(gain * (1u << 24)), __ATOMIC_RELEASE);
    UInt32 dropped = 0;
    Float32 peak = 0;
    for (UInt32 i = 0; i < frames; ++i) {
        uint64_t t = start + i;
        Float32 left = isfinite(src[2 * i]) ? src[2 * i] : 0;
        Float32 right = isfinite(src[2 * i + 1]) ? src[2 * i + 1] : 0;
        peak = fmaxf(peak, fmaxf(fabsf(left), fabsf(right)));
        uint32_t seed = sheng_audio_hash((uint32_t)t ^ (uint32_t)(t >> 32) ^ client);
        RadxaQ8BAudioSlot *dst = gRing + t % c->ring_frames;
        RadxaQ8BAudioSlot previous = __atomic_load_n(dst, __ATOMIC_RELAXED);
        const uint64_t tag = radxa_q8b_audio_tag(t);
        for (;;) {
            // A late write to a period already cleared would echo one wrap later.
            if ((previous >> 32) > (tag >> 32) || t + c->ring_frames < written ||
                t < __atomic_load_n(&c->out_consumed, __ATOMIC_ACQUIRE)) {
                ++dropped;
                break;
            }
            uint32_t pair = gain ? mixFrame(radxa_q8b_audio_pair(previous, t), left * gain, right * gain, seed) : 0;
            if (__atomic_compare_exchange_n(dst, &previous, tag | pair, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
                break;
        }
    }
    if (dropped) __atomic_fetch_add(&c->late_drops, dropped, __ATOMIC_RELAXED);
    if (dropped < frames) {
        __atomic_fetch_max(&c->out_written_host, host, __ATOMIC_RELEASE);
        __atomic_fetch_max(&c->out_written, end, __ATOMIC_RELEASE);
    }
    if (gDiag) {
        UInt32 magnitude = (UInt32)(fminf(peak, 1) * 32767);
        __atomic_fetch_max(&gDiag->mix_peak, magnitude, __ATOMIC_RELAXED);
        __atomic_store_n(&gDiag->io_frames, frames, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gDiag->frames_total, frames, __ATOMIC_RELAXED);
        __atomic_fetch_add(&gDiag->writes, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef driver, CFDictionaryRef description,
                             const AudioServerPlugInClientInfo *client, AudioObjectID *object) {
    (void)driver;
    (void)description;
    (void)client;
    (void)object;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef driver, AudioObjectID object) {
    (void)driver;
    (void)object;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus deviceClient(AudioServerPlugInDriverRef driver, AudioObjectID object,
                             const AudioServerPlugInClientInfo *client) {
    (void)driver;
    (void)client;
    return object == kDevice ? 0 : kAudioHardwareBadDeviceError;
}

static OSStatus configuration(AudioServerPlugInDriverRef driver, AudioObjectID object, UInt64 action, void *info) {
    (void)driver;
    (void)action;
    (void)info;
    return object == kDevice ? 0 : kAudioHardwareBadDeviceError;
}

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);
static AudioServerPlugInDriverInterface gInterface = {
    .QueryInterface = QueryInterface, .AddRef = AddRef, .Release = Release,
    .Initialize = Initialize, .CreateDevice = CreateDevice, .DestroyDevice = DestroyDevice,
    .AddDeviceClient = deviceClient, .RemoveDeviceClient = deviceClient,
    .PerformDeviceConfigurationChange = configuration, .AbortDeviceConfigurationChange = configuration,
    .HasProperty = HasProperty, .IsPropertySettable = IsPropertySettable,
    .GetPropertyDataSize = GetPropertyDataSize, .GetPropertyData = GetPropertyData,
    .SetPropertyData = SetPropertyData, .StartIO = StartIO, .StopIO = StopIO,
    .GetZeroTimeStamp = GetZeroTimeStamp, .WillDoIOOperation = WillDoIOOperation,
    .BeginIOOperation = ioBoundary, .DoIOOperation = DoIOOperation, .EndIOOperation = ioBoundary
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out) {
    if (!out) return E_POINTER;
    *out = NULL;
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    if (!requested) return E_OUTOFMEMORY;
    bool supported = CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID);
    CFRelease(requested);
    if (!supported) return E_NOINTERFACE;
    AddRef(self);
    *out = &gInterfacePtr;
    return S_OK;
}

__attribute__((visibility("default")))
void *RadxaQ8BAudioFactory(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    os_log(OS_LOG_DEFAULT, "RadxaQ8BAudio Factory");
    if (!type || !CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    AddRef(&gInterfacePtr);
    return &gInterfacePtr;
}
