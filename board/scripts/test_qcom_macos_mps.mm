// SPDX-License-Identifier: GPL-2.0-or-later
// CPU Metal bundle loading follows xnulinux's test_carenderer.mm.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <vector>

@interface XcmBundleDeviceStub : NSObject
- (id)initWithAcceleratorPort:(unsigned)port;
@end

static id<MTLDevice> loadBundleDevice(const char *path) {
    NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
    NSBundle *bundle = [NSBundle bundleWithURL:url];
    if (![bundle load]) return nil;
    return (id<MTLDevice>)[(XcmBundleDeviceStub *)[bundle.principalClass alloc] initWithAcceleratorPort:0u];
}

struct RGBA8 {
    uint8_t r, g, b, a;
};
static_assert(sizeof(RGBA8) == 4);
static constexpr int width = 1920, height = 1080, margin = 96;
static constexpr int rectWidth = width - 2 * margin;
static constexpr size_t rowBytes = width * sizeof(RGBA8);
static constexpr RGBA8 orange = {204, 102, 38, 255};

static bool checkPipelineQueries(id<MTLDevice> device, void *bridge) {
    const auto *answers = static_cast<const volatile unsigned long *>(dlsym(bridge, "xm2v_remote_answers"));
    if (!answers) {
        fprintf(stderr, "Missing xm2v_remote_answers\n");
        return false;
    }
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void mark(device uint *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = i + 1; }";
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
    id<MTLFunction> function = [library newFunctionWithName:@"mark"];
    id<MTLComputePipelineState> pipeline = function ? [device newComputePipelineStateWithFunction:function
                                                                                          error:&error] : nil;
    if (!pipeline) {
        fprintf(stderr, "Cannot create compute pipeline: %s\n", error.localizedDescription.UTF8String ?: "unknown");
        return false;
    }
    const unsigned long before = *answers;
    const NSUInteger limit = pipeline.maxTotalThreadsPerThreadgroup;
    const NSUInteger width = pipeline.threadExecutionWidth;
    // Independent baseline from the v7 getters on this pinned llvmpipe
    // backend and the mark kernel. A consistently swapped value must fail.
    bool stable = limit == 1024 && width == 32;
    for (int i = 1; i < 64; ++i) {
        if (pipeline.maxTotalThreadsPerThreadgroup != limit || pipeline.threadExecutionWidth != width)
            stable = false;
    }
    const unsigned long received = *answers - before;
    printf("pipeline max=%lu width=%lu extra_replies=%lu\n", limit, width, received);
    return stable && !received;
}

static bool checkQueuePressure(id<MTLCommandQueue> queue, void *bridge, std::vector<RGBA8> &pixels) {
    const auto *peak = static_cast<const unsigned long *>(dlsym(bridge, "xm2v_qcom_macos_peak_inflight"));
    const auto *throttles = static_cast<const unsigned long *>(dlsym(bridge, "xm2v_qcom_macos_throttles"));
    if (!peak || !throttles) {
        fprintf(stderr, "Missing Q8B queue counters\n");
        return false;
    }
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:width height:height mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [queue.device newTextureWithDescriptor:desc];
    if (!target) {
        fprintf(stderr, "Cannot create queue stress render target\n");
        return false;
    }

    constexpr unsigned frames = 24;
    __block unsigned callbacks = 0;
    __block unsigned failures = 0;
    dispatch_group_t group = dispatch_group_create();
    const auto start = std::chrono::steady_clock::now();
    // Include the serial producer in the deadline so a stalled commit also times out.
    dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        @autoreleasepool {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            for (unsigned frame = 0; frame < frames; ++frame) {
                // Only the queue writes this texture. Each clear encodes its frame number.
                pass.colorAttachments[0].clearColor = MTLClearColorMake((frame + 1) / 255.0, 0, 1, 1);
                id<MTLCommandBuffer> command = [queue commandBuffer];
                id<MTLRenderCommandEncoder> encoder = [command renderCommandEncoderWithDescriptor:pass];
                if (!encoder) {
                    fprintf(stderr, "Cannot encode stress frame %u\n", frame + 1);
                    break;
                }
                [encoder endEncoding];
                const unsigned bit = 1u << frame;
                dispatch_group_enter(group);
                [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
                    const bool duplicate = __atomic_fetch_or(&callbacks, bit, __ATOMIC_RELAXED) & bit;
                    if (duplicate || completed.status != MTLCommandBufferStatusCompleted || completed.error)
                        __atomic_fetch_or(&failures, bit, __ATOMIC_RELAXED);
                    if (!duplicate) dispatch_group_leave(group);
                }];
                [command commit];
            }
        }
    });
    const bool timedOut = dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    const auto duration = std::chrono::steady_clock::now() - start;
    const unsigned seen = __atomic_load_n(&callbacks, __ATOMIC_RELAXED);
    const unsigned failed = __atomic_load_n(&failures, __ATOMIC_RELAXED);
    const unsigned long peakInflight = __atomic_load_n(peak, __ATOMIC_RELAXED);
    const unsigned long throttleCount = __atomic_load_n(throttles, __ATOMIC_RELAXED);
    printf("stress_frames=%u callbacks=%d peak_inflight=%lu throttles=%lu stress_ms=%.3f\n",
           frames, __builtin_popcount(seen), peakInflight, throttleCount,
           std::chrono::duration<double, std::milli>(duration).count());
    if (timedOut || seen != (1u << frames) - 1 || failed || !peakInflight || peakInflight > 3) {
        fprintf(stderr, "Queue stress failed: timeout=%d callbacks=%#x failures=%#x peak=%lu\n",
                timedOut, seen, failed, peakInflight);
        if (timedOut) {
            // Releasing Metal objects could re-enter a bridge lock held by the stalled producer.
            fflush(stdout);
            std::_Exit(1);
        }
        return false;
    }

    [target getBytes:pixels.data() bytesPerRow:rowBytes fromRegion:MTLRegionMake2D(0, 0, width, height)
         mipmapLevel:0];
    const auto bad = std::find_if(pixels.begin(), pixels.end(), [](RGBA8 p) {
        return p.r != frames || p.g != 0 || p.b != 255 || p.a != 255;
    });
    if (bad == pixels.end()) return true;
    fprintf(stderr, "Invalid stress pixel %td: (%u,%u,%u,%u)\n",
            bad - pixels.begin(), bad->r, bad->g, bad->b, bad->a);
    return false;
}

static bool checkFrame(const RGBA8 *pixels, int left) {
    const RGBA8 *row = pixels + (height / 2) * width;
    const RGBA8 center = row[width / 2];
    const int right = left + rectWidth;
    // Both half-opacity transitions must follow the rectangle to its new position.
    const auto blurredEdge = [](int outside, int inside) {
        return outside > 100 && outside < inside && inside < 155;
    };
    if (center.r == orange.r && center.g == orange.g && center.b == orange.b && center.a == 255 &&
        row[left - 32].a < 10 && row[left + 32].a > 245 &&
        blurredEdge(row[left - 1].a, row[left].a) && blurredEdge(row[right].a, row[right - 1].a))
        return true;
    fprintf(stderr, "Invalid blur at x=%d, center=(%u,%u,%u,%u) edge alpha=(%u,%u) (%u,%u)\n",
            left, center.r, center.g, center.b, center.a,
            row[left - 1].a, row[left].a, row[right - 1].a, row[right].a);
    return false;
}

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: test_qcom_macos_mps <bundle_path> <output_path>\n");
        return 2;
    }
    @autoreleasepool {
        id<MTLDevice> device = loadBundleDevice(argv[1]);
        if (!device) {
            fprintf(stderr, "Cannot load CPU Metal device from %s\n", argv[1]);
            return 1;
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:width height:height mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
        id<MTLTexture> source = [device newTextureWithDescriptor:desc];
        id<MTLTexture> destination = [device newTextureWithDescriptor:desc];
        MPSImageGaussianBlur *blur = [[MPSImageGaussianBlur alloc] initWithDevice:device sigma:10.0f];
        if (!queue || !source || !destination || !blur) {
            fprintf(stderr, "Cannot create MPS blur resources\n");
            return 1;
        }

        const MTLRegion region = MTLRegionMake2D(0, 0, width, height);
        std::vector<RGBA8> pixels(width * height);
        NSMutableData *output = [NSMutableData dataWithCapacity:2 * rowBytes * height];
        const int positions[] = {96, 144};
        double elapsed[2];
        for (int frame = 0; frame < 2; ++frame) {
            const int left = positions[frame];
            const auto start = std::chrono::steady_clock::now();
            std::fill(pixels.begin(), pixels.end(), RGBA8{});
            for (int y = margin; y < height - margin; ++y)
                std::fill_n(pixels.data() + y * width + left, rectWidth, orange);
            [source replaceRegion:region mipmapLevel:0 withBytes:pixels.data() bytesPerRow:rowBytes];
            id<MTLCommandBuffer> command = [queue commandBuffer];
            if (!command) {
                fprintf(stderr, "Frame %d could not allocate a command buffer\n", frame + 1);
                return 1;
            }
            [blur encodeToCommandBuffer:command sourceTexture:source destinationTexture:destination];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted || command.error) {
                fprintf(stderr, "Frame %d failed, status=%lu error=%s\n", frame + 1,
                        (unsigned long)command.status, command.error.localizedDescription.UTF8String ?: "none");
                return 1;
            }
            [destination getBytes:pixels.data() bytesPerRow:rowBytes fromRegion:region mipmapLevel:0];
            const auto duration = std::chrono::steady_clock::now() - start;
            elapsed[frame] = std::chrono::duration<double, std::milli>(duration).count();
            if (!checkFrame(pixels.data(), left)) return 1;
            [output appendBytes:pixels.data() length:rowBytes * height];
        }
        NSError *error = nil;
        if (![output writeToFile:[NSString stringWithUTF8String:argv[2]] options:NSDataWritingAtomic error:&error]) {
            fprintf(stderr, "Cannot write %s: %s\n", argv[2], error.localizedDescription.UTF8String);
            return 1;
        }
        printf("first_ms=%.3f second_ms=%.3f\n", elapsed[0], elapsed[1]);
        NSString *path = [@(argv[1]) stringByAppendingPathComponent:@"Contents/Frameworks/libxnu_m2v.dylib"];
        void *bridge = dlopen(path.fileSystemRepresentation, RTLD_NOLOAD | RTLD_NOW);
        if (!bridge) {
            fprintf(stderr, "Cannot open CPU Metal bridge: %s\n", dlerror());
            return 1;
        }
        const bool passed = checkPipelineQueries(device, bridge) && checkQueuePressure(queue, bridge, pixels);
        dlclose(bridge);
        return passed ? 0 : 1;
    }
}
