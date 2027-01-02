// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-sheng build-gop-legacy-display-27.py. See ../UNIXNU-LICENSE.
// Bound the CPU copy by the IOSurface memory descriptor.
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" OSObject *native_legacy_surface_create(OSObject *,void *,OSDictionary *);
extern "C" IOReturn native_legacy_surface_allocate(OSObject *);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" OSObject *native_legacy_default_surface_create(OSObject *root,uint32_t width,uint32_t height) {
    if(!root || !width || !height || width>16384 || height>16384)return nullptr;
    const uint64_t stride=(uint64_t(width)*4+127)&~uint64_t(127);
    const uint64_t bytes=(stride*height+16383)&~uint64_t(16383);
    OSDictionary *properties=OSDictionary::withCapacity(6);
    if(!properties)return nullptr;
    const char *keys[]={"IOSurfaceWidth","IOSurfaceHeight","IOSurfaceBytesPerRow",
                        "IOSurfaceBytesPerElement","IOSurfacePixelFormat","IOSurfaceAllocSize"};
    const uint64_t values[]={width,height,stride,4,0x42475241,bytes};
    bool valid=true;
    for(unsigned i=0;i<6 && valid;++i) {
        OSNumber *number=OSNumber::withNumber(values[i],64);
        valid=number && properties->setObject(keys[i],number);
        if(number)number->release();
    }
    OSObject *surface=valid?native_legacy_surface_create(root,nullptr,properties):nullptr;
    properties->release();
    if(!surface){printf("q8b-gop: default surface factory failed\n");return nullptr;}
    IOReturn status=native_legacy_surface_allocate(surface);
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
    valid=status==kIOReturnSuccess && memory && memory->getLength()>=bytes &&
          native_legacy_surface_width(surface)==width && native_legacy_surface_height(surface)==height &&
          native_legacy_surface_stride(surface)==stride && native_legacy_surface_format(surface)==0x42475241 &&
          native_legacy_surface_planes(surface)==0;
    printf("q8b-gop: default surface %p status 0x%x valid %u %ux%u stride %llu bytes %llu\n",
           surface,status,valid,width,height,stride,bytes);
    if(!valid){surface->release();return nullptr;}
    return surface;
}
extern "C" uint64_t native_legacy_surface_allocation(OSObject *surface) {
    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);return memory?memory->getLength():0;
}
extern "C" IOReturn qcom_dsi_backlight_set_level(int32_t) {return kIOReturnUnsupported;}
extern "C" IOReturn sheng_backlight_set_level(int32_t) {return kIOReturnUnsupported;}
extern "C" IOReturn qcom_dsi_backlight_set_nits(int32_t) {return kIOReturnUnsupported;}
// Fixture omits planar IOSurface getters; strong zero/null fallbacks keep static arm64e links free of chained-fixup imports.
extern "C" uint64_t native_legacy_surface_plane_offset(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_stride(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_width(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_height(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_element(OSObject *,uint32_t) {return 0;}
extern "C" uint64_t native_legacy_surface_plane_size(OSObject *,uint32_t) {return 0;}
extern "C" OSObject *native_legacy_surface_copy_value(OSObject *,const char *,uint32_t *) {return nullptr;}

// Optional interfaces of the common GOP driver. A missing fence or
// compressed surface must report unavailable.
struct NativeAdrenoSurfaceFenceInfo;
extern "C" {
bool native_adreno_both_rings_fences(uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences(uint32_t *, uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_adreno_surface_fence(uint64_t, uint64_t, uint64_t, NativeAdrenoSurfaceFenceInfo *) { return false; }
bool native_adreno_ring_done_lockfree(uint32_t *, uint32_t *) { return false; }
#ifndef QCOM_MACOS_BUILD_ADRENO
void native_adreno_register_display_wake(void (*)(void *), void *) {}
void native_adreno_arm_display_watch(uint32_t, uint32_t, uint32_t, bool) {}
void native_adreno_disarm_display_watch() {}
#endif
void native_adreno_scanout_released() {}
void native_dpu_set_scanout_slot(unsigned, uint64_t) {}
bool native_dpu_retain_ubwc_companion(uint64_t, IOMemoryDescriptor **, uint32_t *, uint32_t *, uint32_t *, uint32_t *) {
    return false;
}
bool native_dpu_query_ubwc_surface(uint64_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *) { return false; }
bool native_dpu_ubwc_companion_matches(uint64_t, const IOMemoryDescriptor *, bool) { return false; }
int native_gpu_trace_enabled() { return 0; }
void native_gpu_trace_record(uint32_t, uint32_t, const uint64_t *, uint32_t) {}
void sheng_gpu_note_display_wait() {}
#ifndef QCOM_MACOS_BUILD_ADRENO
int sheng_dpu_vblank_register(void (*)(void *), void *) { return -1; }
void sheng_dpu_vblank_arm(bool) {}
uint64_t sheng_dpu_vblank_last_abs() { return 0; }
#endif
void sheng_display_standby_notify(bool) {}
void sheng_display_standby_wait_awake() {}
}
