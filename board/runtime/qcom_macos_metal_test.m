// SPDX-License-Identifier: MIT
// One launchd invocation. The exit status reports correctness of the default
// Metal device. Correlate its submissions with the kernel's GPU evidence.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <os/log.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

enum result {
    Passed = 0,
    NoDevice = 1,
    NoQueue = 2,
    InitTimeout = 3,
    WatchdogError = 4,
    WrongDevice = 5,
    DeviceEnumerationFailed = 6,
    BlitSetup = 10,
    BlitCommand = 11,
    BlitMismatch = 12,
    BlitTimeout = 13,
    FilterSetup = 20,
    FilterCommand = 21,
    FilterMismatch = 22,
    FilterTimeout = 23,
    MetalException = 30,
    LibraryFailed = 40,
    ComputeSetup = 41,
    ComputeCommand = 42,
    ComputeMismatch = 43,
    DrawSetup = 44,
    DrawCommand = 45,
    DrawMismatch = 46,
    ShaderTimeout = 47,
};

enum { Side = 128, Count = Side * Side, Bytes = Count * sizeof(uint32_t) };
static volatile sig_atomic_t timeoutCode = InitTimeout;

static void timedOut(int signo)
{
    (void)signo;
    _exit(timeoutCode);
}

static bool completed(id<MTLCommandBuffer> command)
{
    [command commit];
    [command waitUntilCompleted];
    return command.status == MTLCommandBufferStatusCompleted && !command.error;
}

static enum result checkBlit(id<MTLCommandQueue> queue, unsigned *matched)
{
    id<MTLBuffer> scratch = [queue.device newBufferWithLength:Bytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> output = [queue.device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    void *initial = output.contents;
    if (!scratch || !initial) return BlitSetup;
    memset(initial, 0, Bytes);

    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
    if (!blit) return BlitSetup;
    [blit fillBuffer:scratch range:NSMakeRange(0, Bytes / 2) value:0xa5];
    [blit fillBuffer:scratch range:NSMakeRange(Bytes / 2, Bytes / 2) value:0x3c];
    [blit copyFromBuffer:scratch sourceOffset:0 toBuffer:output destinationOffset:0 size:Bytes];
    [blit endEncoding];
    if (!completed(command)) return BlitCommand;

    const uint32_t *words = output.contents;
    if (!words) return BlitCommand;
    for (unsigned i = 0; i < Count; ++i)
        *matched += words[i] == (i < Count / 2 ? 0xa5a5a5a5u : 0x3c3c3c3cu);
    return *matched == Count ? Passed : BlitMismatch;
}

static enum result checkFilter(id<MTLCommandQueue> queue, unsigned *matched)
{
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:Side height:Side mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    id<MTLTexture> source = [queue.device newTextureWithDescriptor:desc];
    id<MTLTexture> target = [queue.device newTextureWithDescriptor:desc];
    MPSImageAreaMax *filter = [[MPSImageAreaMax alloc] initWithDevice:queue.device kernelWidth:3 kernelHeight:3];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    if (!source || !target || !filter || !command) return FilterSetup;

    // Opposing gradients put the channel maxima on different sides of
    // each 3x3 window. All values are exact RGBA8 samples, including edges.
    struct pixel { uint8_t r, g, b, a; } pixels[Side][Side];
    for (int y = 0; y < Side; ++y)
        for (int x = 0; x < Side; ++x)
            pixels[y][x] = (struct pixel){x, y, 255 - x - y, 255};

    MTLRegion region = MTLRegionMake2D(0, 0, Side, Side);
    [source replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof pixels[0]];
    memset(pixels, 0, sizeof pixels);
    [target replaceRegion:region mipmapLevel:0 withBytes:pixels bytesPerRow:sizeof pixels[0]];
    [filter encodeToCommandBuffer:command sourceTexture:source destinationTexture:target];
    if (!completed(command)) return FilterCommand;
    [target getBytes:pixels bytesPerRow:sizeof pixels[0] fromRegion:region mipmapLevel:0];

    for (int y = 0; y < Side; ++y) {
        for (int x = 0; x < Side; ++x) {
            struct pixel p = pixels[y][x];
            *matched += p.r == MIN(x + 1, Side - 1) && p.g == MIN(y + 1, Side - 1) &&
                        p.b == 255 - MAX(x - 1, 0) - MAX(y - 1, 0) && p.a == 255;
        }
    }
    return *matched == Count ? Passed : FilterMismatch;
}

#if QCOM_MACOS_NATIVE_SHADERS
// Compile original MSL on the guest. The two commands exercise the A690
// compiler and both pipeline types independently of Apple's MPS library.
static enum result checkCompute(id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    id<MTLFunction> function = [lib newFunctionWithName:@"radxa_q8b_adreno_compute"];
    if (!function) return ComputeSetup;
    id<MTLComputePipelineState> kernel = [queue.device newComputePipelineStateWithFunction:function error:nil];
    id<MTLBuffer> input = [queue.device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [queue.device newBufferWithLength:Bytes options:MTLResourceStorageModeShared];
    if (!kernel || !input.contents || !output.contents || kernel.maxTotalThreadsPerThreadgroup < 64)
        return ComputeSetup;
    uint32_t *values = input.contents;
    const uint32_t salt = (uint32_t)getpid();
    for (uint32_t i = 0; i < Count; ++i) values[i] = i * 37u + salt;
    memset(output.contents, 0, Bytes);
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLComputeCommandEncoder> compute = [command computeCommandEncoder];
    if (!compute) return ComputeSetup;
    [compute setComputePipelineState:kernel];
    [compute setBuffer:input offset:0 atIndex:0];
    [compute setBuffer:output offset:0 atIndex:1];
    [compute dispatchThreadgroups:MTLSizeMake(Count / 64, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
    [compute endEncoding];
    if (!completed(command)) return ComputeCommand;
    const uint32_t *results = output.contents;
    for (uint32_t i = 0; i < Count; ++i) {
        const uint32_t x = i * 37u + salt;
        if (results[i] != ((x * 17u + i) ^ (x >> 3))) return ComputeMismatch;
    }
    return Passed;
}

static enum result checkDraw(id<MTLCommandQueue> queue, id<MTLLibrary> lib)
{
    MTLRenderPipelineDescriptor *descriptor = [MTLRenderPipelineDescriptor new];
    descriptor.vertexFunction = [lib newFunctionWithName:@"radxa_q8b_adreno_vertex"];
    descriptor.fragmentFunction = [lib newFunctionWithName:@"radxa_q8b_adreno_fragment"];
    descriptor.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    if (!descriptor.vertexFunction || !descriptor.fragmentFunction) return DrawSetup;
    id<MTLRenderPipelineState> pipeline = [queue.device newRenderPipelineStateWithDescriptor:descriptor error:nil];
    MTLTextureDescriptor *target = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:Side height:Side mipmapped:NO];
    target.storageMode = MTLStorageModeShared;
    target.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> surface = [queue.device newTextureWithDescriptor:target];
    if (!pipeline || !surface) return DrawSetup;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = surface;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLRenderCommandEncoder> draw = [command renderCommandEncoderWithDescriptor:pass];
    if (!draw) return DrawSetup;
    [draw setRenderPipelineState:pipeline];
    [draw setViewport:(MTLViewport){0, 0, Side, Side, 0, 1}];
    [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [draw endEncoding];
    if (!completed(command)) return DrawCommand;
    uint8_t pixels[Side][Side][4] = {};
    [surface getBytes:pixels bytesPerRow:sizeof pixels[0] fromRegion:MTLRegionMake2D(0, 0, Side, Side) mipmapLevel:0];
    for (unsigned y = 0; y < Side; ++y) {
        for (unsigned x = 0; x < Side; ++x) {
            uint8_t *p = pixels[y][x];
            if (p[0] != ((x & 16) ? 255 : 0) || p[1] != ((y & 16) ? 255 : 0) ||
                p[2] != (((x ^ y) & 32) ? 255 : 0) || p[3] != 255) return DrawMismatch;
        }
    }
    return Passed;
}

static enum result checkShaders(id<MTLCommandQueue> queue)
{
    NSString *source =
        @"#include <metal_stdlib>\nusing namespace metal;\n"
        @"kernel void radxa_q8b_adreno_compute(device const uint *inData [[buffer(0)]], "
        @"device uint *outData [[buffer(1)]], uint i [[thread_position_in_grid]]) {"
        @"  uint x = inData[i]; outData[i] = (x * 17u + i) ^ (x >> 3); }\n"
        @"vertex float4 radxa_q8b_adreno_vertex(uint id [[vertex_id]]) {"
        @"  return float4(id == 1 ? 3.0 : -1.0, id == 2 ? 3.0 : -1.0, 0, 1); }\n"
        @"fragment float4 radxa_q8b_adreno_fragment(float4 p [[position]]) {"
        @"  uint2 xy = uint2(p.xy);"
        @"  return float4((xy.x >> 4) & 1u, (xy.y >> 4) & 1u, ((xy.x ^ xy.y) >> 5) & 1u, 1); }";
    id<MTLLibrary> lib = [queue.device newLibraryWithSource:source options:nil error:nil];
    if (!lib) return LibraryFailed;
    enum result status = checkCompute(queue, lib);
    return status == Passed ? checkDraw(queue, lib) : status;
}
#endif

static enum result run(unsigned *words, unsigned *pixels)
{
    // launchd can start us before the accelerator registers. The alarm
    // covers blocking device discovery, encoding, commit and readback too.
    alarm(60);
    id<MTLCommandQueue> queue = nil;
    enum result unavailable = NoDevice;
    for (unsigned attempt = 0; attempt < 45; ++attempt) {
        if (attempt) sleep(1);
        @autoreleasepool {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device) continue;
#if RADXA_Q8B_EXPECT_A690
            if (!device.registryID || ![device.name containsString:@"Adreno 690"] || !device.hasUnifiedMemory)
                return WrongDevice;
            unsigned matches = 0;
            for (id<MTLDevice> candidate in MTLCopyAllDevices()) {
                if (candidate.registryID == device.registryID && [candidate.name isEqualToString:device.name])
                    ++matches;
            }
            if (matches != 1) return DeviceEnumerationFailed;
#endif
            unavailable = NoQueue;
            queue = [device newCommandQueue];
            if (queue && queue.device.registryID != device.registryID) return WrongDevice;
            if (queue) break;
        }
    }
    if (!queue) return unavailable;

    timeoutCode = BlitTimeout;
    alarm(20);
    enum result status = checkBlit(queue, words);
    if (status != Passed) return status;
    timeoutCode = FilterTimeout;
    alarm(30);
    status = checkFilter(queue, pixels);
#if QCOM_MACOS_NATIVE_SHADERS
    if (status != Passed) return status;
    timeoutCode = ShaderTimeout;
    alarm(60);
    status = checkShaders(queue);
#endif
    alarm(0);
    return status;
}

int main(void)
{
    struct sigaction action = {.sa_handler = timedOut};
    sigset_t alarms;
    sigemptyset(&action.sa_mask);
    sigemptyset(&alarms);
    sigaddset(&alarms, SIGALRM);
    unsigned words = 0, pixels = 0;
    enum result status = WatchdogError;
    if (!sigaction(SIGALRM, &action, NULL) && !sigprocmask(SIG_UNBLOCK, &alarms, NULL)) {
        @try {
            @autoreleasepool {
                status = run(&words, &pixels);
            }
        } @catch (NSException *exception) {
            status = MetalException;
        }
    }
    os_log(OS_LOG_DEFAULT, "QcomMacosMetal status=%{public}u words=%{public}u pixels=%{public}u",
           status, words, pixels);
    printf("QcomMacosMetal status=%u words=%u pixels=%u\n", status, words, pixels);
    return status;
}
