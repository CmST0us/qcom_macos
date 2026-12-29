// SPDX-License-Identifier: MIT
// q8b-video [--codec h264|hevc|both] [--1080p|--4k60] [--resume]
// One launchd invocation. Only compressed samples survive the encoder session.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <CoreVideo/CoreVideo.h>
#include <IOSurface/IOSurface.h>
#include <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <os/lock.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

enum { Frames = 12, FPS = 30, Columns = 8, Rows = 6, MaxError = 8 };
enum { UhdFrames = 600, UhdFPS = 60, Depth = 4 };
_Static_assert(Columns % Depth == 0, "Each reused surface must keep its color bar phase");
enum { StartSeconds = 35, CodecTimeout = 30, NoteLimit = 300 };
static const char noteKey[] = "kern.q8b_video_note";

struct frame {
    CMSampleBufferRef sample;
    bool decoded;
};

struct trial {
    CMVideoCodecType codec;
    int width, height;
    unsigned count, fps;
    bool enc_hw, dec_hw;
    os_unfair_lock lock;
    struct frame frames[UhdFrames];
    unsigned order[UhdFrames];
    dispatch_semaphore_t reusable[Depth], pictureDone;
    uint64_t encodeNs, decodeNs;
    unsigned encoded, decoded, verified;
    uint32_t firstSurface;
    size_t bytes;
    const char *stage;
    OSStatus status;
};

// Callbacks may run during submission. Never hold the lock across a VT call.
static bool check(struct trial *t, const char *stage, OSStatus status)
{
    os_unfair_lock_lock(&t->lock);
    if (status && !t->status) {
        t->stage = stage;
        t->status = status;
    }
    bool ok = !t->status;
    os_unfair_lock_unlock(&t->lock);
    return ok;
}

struct color { uint8_t y, cb, cr; };

// Moving 75% color bars over the frame/codec ID. The two bottom rows
// carry a 16-bit tag, including 10 bits of frame number.
// The ID distinguishes even frames whose bars have wrapped around.
static struct color tile(CMVideoCodecType codec, unsigned frame, unsigned col, unsigned row)
{
    static const struct color bars[Columns] = {
        {180, 128, 128}, {168, 44, 136}, {145, 147, 44}, {133, 63, 52},
        {63, 193, 204}, {51, 109, 212}, {28, 212, 120}, {16, 128, 128},
    };
    if (row < 4) return bars[(col + frame * (Columns / Depth)) % Columns];
    unsigned code = 0xa800 | (codec == kCMVideoCodecType_HEVC ? 0x400 : 0) | (frame + 1);
    return bars[3 + ((code >> ((row - 4) * Columns + col)) & 1)];
}

// The short test visits the entire picture. On UHD, verify the center of
// every tile on every frame and the full image at each one-second boundary.
static bool chart(const struct trial *t, CVPixelBufferRef image, unsigned frame, bool verify)
{
    uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    uint8_t *chroma = CVPixelBufferGetBaseAddressOfPlane(image, 1);
    size_t yStride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    size_t uvStride = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
    unsigned w = t->width / Columns, h = t->height / Rows;
    if (!luma || !chroma || yStride < (size_t)t->width || uvStride < (size_t)t->width)
        return false;
    bool sample = verify && t->count == UhdFrames && frame % UhdFPS && frame + 1 < t->count;
    unsigned span = sample ? 32 : w, lines = sample ? 16 : h;

    for (unsigned row = 0; row < Rows; ++row) {
        for (unsigned col = 0; col < Columns; ++col) {
            struct color c = tile(t->codec, frame, col, row);
            // The callback returned this exact surface. Repaint changed
            // tag cells and leave its pre-rendered bars in place.
            if (!verify && t->count == UhdFrames && frame >= Depth &&
                c.y == tile(t->codec, frame - Depth, col, row).y) continue;
            unsigned left = col * w + (w - span) / 2, top = row * h + (h - lines) / 2;
            unsigned dy = 0, du = 0, dv = 0;
            for (unsigned y = 0; y < lines; ++y) {
                uint8_t *p = luma + (top + y) * yStride + left;
                if (verify) {
                    for (unsigned x = 0; x < span; ++x) dy += abs(p[x] - c.y);
                } else {
                    memset(p, c.y, span);
                }
            }
            for (unsigned y = 0; y < lines / 2; ++y) {
                uint8_t *p = chroma + (top / 2 + y) * uvStride + left;
                for (unsigned x = 0; x < span; x += 2) {
                    if (verify) {
                        du += abs(p[x] - c.cb);
                        dv += abs(p[x + 1] - c.cr);
                    } else {
                        p[x] = c.cb;
                        p[x + 1] = c.cr;
                    }
                }
            }
            unsigned limit = MaxError * span * lines;
            if (dy > limit || du > limit / 4 || dv > limit / 4) return false;
        }
    }
    return true;
}

static OSStatus pixels(const struct trial *t, CVPixelBufferRef image, unsigned frame, bool verify)
{
    size_t w = t->width, h = t->height;
    if (!image || CFGetTypeID(image) != CVPixelBufferGetTypeID() ||
        CVPixelBufferGetPixelFormatType(image) != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        CVPixelBufferGetWidth(image) != w || CVPixelBufferGetHeight(image) != h ||
        CVPixelBufferGetPlaneCount(image) != 2 ||
        CVPixelBufferGetWidthOfPlane(image, 0) != w || CVPixelBufferGetHeightOfPlane(image, 0) != h ||
        CVPixelBufferGetWidthOfPlane(image, 1) != w / 2 || CVPixelBufferGetHeightOfPlane(image, 1) != h / 2)
        return EINVAL;

    CVPixelBufferLockFlags flags = verify ? kCVPixelBufferLock_ReadOnly : 0;
    CVReturn status = CVPixelBufferLockBaseAddress(image, flags);
    if (status) return status;
    bool valid = chart(t, image, frame, verify);
    status = CVPixelBufferUnlockBaseAddress(image, flags);
    return valid ? status : EILSEQ;
}

static unsigned indexOf(const struct trial *t, const void *source)
{
    for (unsigned i = 0; i < t->count; ++i)
        if (source == &t->frames[i]) return i;
    return t->count;
}

static CMTime presentation(const struct trial *t, unsigned frame)
{
    return CMTimeMake(t->fps + frame, t->fps);
}

static bool timing(const struct trial *t, unsigned frame, CMTime pts, CMTime duration)
{
    return CMTIME_IS_NUMERIC(pts) && pts.timescale > 0 && !CMTimeCompare(pts, presentation(t, frame)) &&
           CMTIME_IS_NUMERIC(duration) && duration.timescale > 0 && !CMTimeCompare(duration, CMTimeMake(1, t->fps));
}

// A parameter-set-only or truncated sample is not a picture. Read just the
// length and NAL header of each unit, also for non-contiguous block buffers.
static bool containsPicture(CMFormatDescriptionRef format, CMBlockBufferRef data)
{
    bool hevc = CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC;
    int prefix = 0;
    size_t sets = 0;
    OSStatus status = hevc
        ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, 0, NULL, NULL, &sets, &prefix)
        : CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, &sets, &prefix);
    if (status || sets < (hevc ? 3u : 2u) || (prefix != 1 && prefix != 2 && prefix != 4)) return false;

    size_t length = CMBlockBufferGetDataLength(data), header = hevc ? 2 : 1;
    bool picture = false;
    for (size_t pos = 0; pos < length;) {
        uint8_t bytes[6];
        if (length - pos < prefix + header ||
            CMBlockBufferCopyDataBytes(data, pos, prefix + header, bytes)) return false;
        size_t size = 0;
        for (int i = 0; i < prefix; ++i) size = (size << 8) | bytes[i];
        pos += prefix;
        if (size < header || size > length - pos || (bytes[prefix] & 0x80)) return false;
        unsigned type = hevc ? (bytes[prefix] >> 1) & 63 : bytes[prefix] & 31;
        if (hevc ? type <= 31 : (type >= 1 && type <= 5)) {
            if (size == header) return false;
            picture = true;
        }
        pos += size;
    }
    return picture;
}

static size_t compressedSize(const struct trial *t, CMSampleBufferRef sample)
{
    if (!sample || !CMSampleBufferIsValid(sample) || !CMSampleBufferDataIsReady(sample) ||
        CMSampleBufferGetNumSamples(sample) != 1) return 0;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    if (!data || !format || CMFormatDescriptionGetMediaType(format) != kCMMediaType_Video ||
        CMFormatDescriptionGetMediaSubType(format) != t->codec) return 0;
    CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format);
    if (size.width != t->width || size.height != t->height) return 0;
    size_t length = CMBlockBufferGetDataLength(data);
    if (!length || length != CMSampleBufferGetTotalSampleSize(sample)) return 0;
    return containsPicture(format, data) ? length : 0;
}

static void encoded(void *context, void *source, OSStatus status, VTEncodeInfoFlags flags,
                    CMSampleBufferRef sample)
{
    struct trial *t = context;
    unsigned i = indexOf(t, source);
    if (!check(t, "enc_callback", status) ||
        !check(t, "enc_dropped", flags & kVTEncodeInfo_FrameDropped ? EIO : 0) ||
        !check(t, "enc_source", i == t->count ? EINVAL : 0)) return;
    size_t bytes = compressedSize(t, sample);
    if (!check(t, "enc_sample", bytes ? 0 : EINVAL) ||
        !check(t, "enc_time", timing(t, i, CMSampleBufferGetPresentationTimeStamp(sample),
                                    CMSampleBufferGetDuration(sample)) ? 0 : EILSEQ)) return;

    // VT emits compressed samples in decode order, which can differ from PTS order.
    os_unfair_lock_lock(&t->lock);
    bool duplicate = t->frames[i].sample != NULL;
    if (!duplicate) {
        t->frames[i].sample = (CMSampleBufferRef)CFRetain(sample);
        t->order[t->encoded++] = i;
        t->bytes += bytes;
    }
    os_unfair_lock_unlock(&t->lock);
    if (duplicate) check(t, "enc_duplicate", EEXIST);
    else if (t->reusable[i % Depth]) dispatch_semaphore_signal(t->reusable[i % Depth]);
}

static const VTDecodeInfoFlags badDecode = kVTDecodeInfo_FrameDropped |
    kVTDecodeInfo_SkippedLeadingFrameDropped | kVTDecodeInfo_FrameInterrupted;

static void decoded(void *context, void *source, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime pts, CMTime duration)
{
    struct trial *t = context;
    unsigned i = indexOf(t, source);
    if (!check(t, "dec_callback", status) ||
        !check(t, "dec_dropped", flags & badDecode ? EIO : 0) ||
        !check(t, "dec_source", i == t->count || !image ? EINVAL : 0)) return;
    os_unfair_lock_lock(&t->lock);
    bool duplicate = t->frames[i].decoded;
    if (!duplicate) {
        t->frames[i].decoded = true;
        ++t->decoded;
    }
    os_unfair_lock_unlock(&t->lock);
    if (!check(t, "dec_duplicate", duplicate ? EEXIST : 0) ||
        !check(t, "dec_time", timing(t, i, pts, duration) ? 0 : EILSEQ) ||
        !check(t, "dec_pixels", pixels(t, image, i, true))) return;
    os_unfair_lock_lock(&t->lock);
    ++t->verified;
    os_unfair_lock_unlock(&t->lock);
    if (t->pictureDone) dispatch_semaphore_signal(t->pictureDone);
}

static CFDictionaryRef requireHardware(CFStringRef key)
{
    const void *keys[] = {key}, *values[] = {kCFBooleanTrue};
    return CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                              &kCFTypeDictionaryValueCallBacks);
}

static CFDictionaryRef attributes(bool uhd)
{
    int nv12 = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    CFNumberRef format = CFNumberCreate(NULL, kCFNumberIntType, &nv12);
    // CoreVideo copies and populates this dictionary. The copy must retain its values.
    CFDictionaryRef surface = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                &kCFTypeDictionaryValueCallBacks);
    CFMutableDictionaryRef attrs = NULL;
    if (format && surface) {
        attrs = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        if (attrs) {
            CFDictionarySetValue(attrs, kCVPixelBufferPixelFormatTypeKey, format);
            CFDictionarySetValue(attrs, kCVPixelBufferIOSurfacePropertiesKey, surface);
        }
        if (attrs && uhd) {
            // Match Iris' 3840x2176 storage while keeping 2160 visible lines.
            const CFStringRef keys[] = {kCVPixelBufferExtendedPixelsBottomKey, kCVPixelBufferPlaneAlignmentKey,
                                        kCVPixelBufferBytesPerRowAlignmentKey};
            const int values[] = {16, 4096, 256};
            for (unsigned i = 0; i < 3; ++i) {
                CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &values[i]);
                if (!n) { CFRelease(attrs); attrs = NULL; break; }
                CFDictionarySetValue(attrs, keys[i], n);
                CFRelease(n);
            }
        }
    }
    if (surface) CFRelease(surface);
    if (format) CFRelease(format);
    return attrs;
}

static OSStatus hardware(VTSessionRef session, CFStringRef key, bool *usingHardware)
{
    CFTypeRef value = NULL;
    OSStatus status = VTSessionCopyProperty(session, key, NULL, &value);
    *usingHardware = !status && value == kCFBooleanTrue;
    if (value) CFRelease(value);
    if (status) return status;
    return *usingHardware ? 0 : ENOTSUP;
}

static OSStatus setNumber(VTSessionRef session, CFStringRef key, int value)
{
    CFNumberRef n = CFNumberCreate(NULL, kCFNumberIntType, &value);
    if (!n) return ENOMEM;
    OSStatus status = VTSessionSetProperty(session, key, n);
    CFRelease(n);
    return status;
}

static bool waitForOutput(struct trial *t, dispatch_semaphore_t signal, const char *stage)
{
    if (!check(t, stage, 0)) return false;
    dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC);
    return check(t, stage, dispatch_semaphore_wait(signal, deadline) ? ETIMEDOUT : 0);
}

static void encode(struct trial *t, CFDictionaryRef attrs)
{
    VTCompressionSessionRef encoder = NULL;
    CVPixelBufferRef inputs[Frames] = {};
    bool uhd = t->count == UhdFrames;
    unsigned poolSize = uhd ? Depth : Frames;
    CFDictionaryRef spec = requireHardware(kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder);
    if (!check(t, "enc_spec", spec ? 0 : ENOMEM)) return;
    OSStatus status = VTCompressionSessionCreate(NULL, t->width, t->height, t->codec, spec, attrs,
                                                NULL, encoded, t, &encoder);
    CFRelease(spec);
    CFStringRef key = kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder;
    if (!check(t, "enc_create", status) || !check(t, "enc_session", encoder ? 0 : EIO)) goto out;
    if (uhd && (!check(t, "enc_fps", setNumber(encoder, kVTCompressionPropertyKey_ExpectedFrameRate, t->fps)) ||
                !check(t, "enc_rate", setNumber(encoder, kVTCompressionPropertyKey_AverageBitRate, 20000000)) ||
                !check(t, "enc_gop", setNumber(encoder, kVTCompressionPropertyKey_MaxKeyFrameInterval, t->fps)) ||
                !check(t, "enc_order", VTSessionSetProperty(encoder, kVTCompressionPropertyKey_AllowFrameReordering,
                                                           kCFBooleanFalse)))) goto out;
    if (!check(t, "enc_prepare", VTCompressionSessionPrepareToEncodeFrames(encoder)) ||
        !check(t, "enc_hw", hardware(encoder, key, &t->enc_hw))) goto out;
    CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(encoder);
    if (!check(t, "enc_pool", pool ? 0 : ENOMEM)) goto out;
    for (unsigned i = 0; i < poolSize; ++i) {
        if (uhd) {
            t->reusable[i] = dispatch_semaphore_create(0);
            if (!check(t, "enc_slot", t->reusable[i] ? 0 : ENOMEM)) goto out;
        }
        status = CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &inputs[i]);
        if (!check(t, "enc_buffer", status) || !check(t, "enc_pixels", pixels(t, inputs[i], i, false))) goto out;
    }
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned i = 0; i < t->count; ++i) {
        unsigned slot = i % poolSize;
        CVPixelBufferRef input = inputs[slot];
        if (i >= poolSize && (!waitForOutput(t, t->reusable[slot], "enc_wait") ||
                           !check(t, "enc_pixels", pixels(t, input, i, false)))) break;
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(input);
        if (!i && surface) t->firstSurface = IOSurfaceGetID(surface);
        VTEncodeInfoFlags flags = 0;
        status = VTCompressionSessionEncodeFrame(encoder, input, presentation(t, i), CMTimeMake(1, t->fps),
                                                 NULL, &t->frames[i], &flags);
        if (!check(t, "enc_submit", status) ||
            !check(t, "enc_dropped", flags & kVTEncodeInfo_FrameDropped ? EIO : 0)) break;
    }
    check(t, "enc_drain", VTCompressionSessionCompleteFrames(encoder, kCMTimeInvalid));
    t->encodeNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    check(t, "enc_hw", hardware(encoder, key, &t->enc_hw));
out:
    if (encoder) {
        VTCompressionSessionInvalidate(encoder);
        CFRelease(encoder);
    }
    for (unsigned i = 0; i < poolSize; ++i) {
        if (inputs[i]) CFRelease(inputs[i]);
        if (uhd && t->reusable[i]) dispatch_release(t->reusable[i]);
    }
    check(t, "enc_count", t->encoded == t->count && t->bytes ? 0 : EIO);
}

static void decode(struct trial *t, CFDictionaryRef attrs)
{
    VTDecompressionSessionRef decoder = NULL;
    CFDictionaryRef spec = requireHardware(kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder);
    if (!check(t, "dec_spec", spec ? 0 : ENOMEM)) return;
    VTDecompressionOutputCallbackRecord callback = {decoded, t};
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(t->frames[t->order[0]].sample);
    OSStatus status = VTDecompressionSessionCreate(NULL, format, spec, attrs, &callback, &decoder);
    CFRelease(spec);
    CFStringRef key = kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder;
    if (!check(t, "dec_create", status) || !check(t, "dec_session", decoder ? 0 : EIO) ||
        !check(t, "dec_hw", hardware(decoder, key, &t->dec_hw))) goto out;
    if (t->count == UhdFrames) {
        t->pictureDone = dispatch_semaphore_create(0);
        if (!check(t, "dec_slot", t->pictureDone ? 0 : ENOMEM)) goto out;
    }
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned i = 0; i < t->count; ++i) {
        if (i >= Depth && t->pictureDone && !waitForOutput(t, t->pictureDone, "dec_wait")) break;
        struct frame *frame = &t->frames[t->order[i]];
        VTDecodeInfoFlags flags = 0;
        status = VTDecompressionSessionDecodeFrame(decoder, frame->sample,
            kVTDecodeFrame_EnableAsynchronousDecompression, frame, &flags);
        if (!check(t, "dec_submit", status) ||
            !check(t, "dec_dropped", flags & badDecode ? EIO : 0)) break;
    }
    // Also finishes delayed frames. Keep the source references alive through invalidation.
    check(t, "dec_drain", VTDecompressionSessionWaitForAsynchronousFrames(decoder));
    t->decodeNs = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
    check(t, "dec_hw", hardware(decoder, key, &t->dec_hw));
out:
    if (decoder) {
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
    }
    if (t->pictureDone) dispatch_release(t->pictureDone);
    check(t, "dec_count", t->decoded == t->count && t->verified == t->count ? 0 : EIO);
}

static void roundTrip(struct trial *t)
{
    CFDictionaryRef attrs = attributes(t->count == UhdFrames);
    if (!check(t, "attributes", attrs ? 0 : ENOMEM)) return;
    encode(t, attrs);
    if (!t->status) decode(t, attrs);
    for (unsigned i = 0; i < t->count; ++i)
        if (t->frames[i].sample) CFRelease(t->frames[i].sample);
    CFRelease(attrs);
}

static bool note(bool board, char *line, int length)
{
    if (length <= 0 || length > NoteLimit) return false;
    if (board) return sysctlbyname(noteKey, NULL, NULL, line, (size_t)length) == 0;
    return puts(line) >= 0 && fflush(stdout) == 0;
}

static void timedOut(int sig)
{
    (void)sig;
    _exit(124);
}

int main(int argc, char **argv)
{
    bool fullHD = false, uhd = false, resume = false;
    const char *codec = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--1080p") && !fullHD && !uhd) fullHD = true;
        else if (!strcmp(argv[i], "--4k60") && !fullHD && !uhd) uhd = true;
        else if (!strcmp(argv[i], "--resume") && !resume) resume = true;
        else if (!strcmp(argv[i], "--codec") && !codec && i + 1 < argc) codec = argv[++i];
        else goto usage;
    }
    if (!codec) codec = "both";
    bool both = !strcmp(codec, "both");
    if (resume && !both) goto usage;
    if (!both && strcmp(codec, "h264") && strcmp(codec, "hevc")) goto usage;

    // The console endpoint is write-only. Its name can be resolved without sending a record.
    int mib[CTL_MAXNAME];
    size_t count = CTL_MAXNAME;
    bool board = !sysctlnametomib(noteKey, mib, &count);
    // A launchd job must deliver its evidence to the kernel. Only a standalone
    // invocation on a host without the Q8B endpoint may use stdout.
    if (!board && (errno != ENOENT || getppid() == 1)) return 1;
    struct sigaction action = {.sa_handler = timedOut};
    sigset_t alarms;
    sigemptyset(&action.sa_mask);
    sigemptyset(&alarms);
    sigaddset(&alarms, SIGALRM);
    if (sigaction(SIGALRM, &action, NULL) || sigprocmask(SIG_UNBLOCK, &alarms, NULL)) return 1;
    if (board) {
        alarm(StartSeconds + CodecTimeout);
        unsigned uptime;
        while ((uptime = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000000) < StartSeconds)
            sleep(StartSeconds - uptime);
    }

    char line[NoteLimit + 1];
    unsigned passed = 0, total = both ? 2 : 1;
    for (unsigned i = 0; i < 2; ++i) {
        const char *name = i ? "hevc" : "h264";
        if (!both && strcmp(name, codec)) continue;
        struct trial t = {.codec = i ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                          .width = fullHD ? 1920 : 640, .height = fullHD ? 1080 : 480,
                          .fps = FPS, .count = Frames,
                          .lock = OS_UNFAIR_LOCK_INIT, .stage = "done"};
        if (uhd) {
            t.width = 3840;
            t.height = 2160;
            t.fps = UhdFPS;
            t.count = UhdFrames;
        }
        alarm(uhd ? 60 : CodecTimeout);
        // The Gen2 core autosuspends after 1.5 s idle. Only the hardware
        // counters can confirm that this gap actually exercised resume.
        if (resume && i == 1) sleep(3);
        roundTrip(&t);
        int length = snprintf(line, sizeof line,
            "[q8b-video] codec=%s width=%d height=%d frames=%d enc_hw=%d dec_hw=%d "
            "encoded=%u decoded=%u verified=%u bytes=%zu stage=%s status=%d rc=%d",
            name, t.width, t.height, t.count, t.enc_hw, t.dec_hw, t.encoded, t.decoded, t.verified,
            t.bytes, t.stage, (int)t.status, t.status != 0);
        if (uhd && length > 0 && (size_t)length < sizeof line)
            length += snprintf(line + length, sizeof line - (size_t)length,
                               " fps=%u enc_ns=%llu dec_ns=%llu", t.fps,
                               (unsigned long long)t.encodeNs, (unsigned long long)t.decodeNs);
        if (t.status && length > 0 && (size_t)length < sizeof line)
            length += snprintf(line + length, sizeof line - (size_t)length, " input_id=%u", t.firstSurface);
        if (note(board, line, length) && !t.status) ++passed;
    }
    int length = snprintf(line, sizeof line, "[q8b-video] done=1 passed=%u total=%u rc=%d",
                          passed, total, passed != total);
    bool reported = note(board, line, length);
    alarm(0);
    return !reported || passed != total;

usage:
    fputs("usage: q8b-video [--codec h264|hevc|both] [--1080p|--4k60] [--resume]\n", stderr);
    return 2;
}
