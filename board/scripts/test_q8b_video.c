// SPDX-License-Identifier: MIT
// The short macOS round trips require both hardware codecs. The UHD tests
// feed synthetic NV12 pictures directly to the decoder callback.
#include <VideoToolbox/VideoToolbox.h>
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static struct {
    unsigned uptime, count, checks;
    char rows[3][301];
    bool missingEndpoint;
    unsigned rejectRow, replaceCheck;
    CFTypeRef replacement;
    OSStatus error;
} board;

static int lookup(const char *name, int *mib, size_t *count)
{
    assert(!strcmp(name, "kern.q8b_video_note") && mib && *count >= 2);
    if (board.missingEndpoint) {
        errno = ENOENT;
        return -1;
    }
    *count = 2;
    return 0;
}

static int capture(const char *name, void *old, size_t *oldSize, void *data, size_t size)
{
    assert(!strcmp(name, "kern.q8b_video_note") && !old && !oldSize);
    assert(board.uptime >= 35 && board.count < 3 && size >= 12 && size <= 300);
    assert(!memcmp(data, "[q8b-video] ", 12));
    const unsigned char *bytes = data;
    for (size_t i = 0; i < size; ++i) assert(bytes[i] >= ' ' && bytes[i] <= '~');
    memcpy(board.rows[board.count++], data, size);
    if (board.count != board.rejectRow) return 0;
    errno = EIO;
    return -1;
}

static uint64_t fakeClock(clockid_t clock)
{
    assert(clock == CLOCK_UPTIME_RAW);
    return board.uptime * UINT64_C(1000000000);
}

static unsigned delay(unsigned seconds)
{
    if (board.uptime < 35) assert(seconds == 35 - board.uptime);
    else assert(board.count == 1 && seconds == 3);
    board.uptime += seconds;
    return 0;
}

static OSStatus property(VTSessionRef session, CFStringRef key, CFAllocatorRef allocator, void *out)
{
    assert(board.uptime >= 35);
    assert(key == kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder ||
           key == kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder);
    if (++board.checks != board.replaceCheck) return VTSessionCopyProperty(session, key, allocator, out);
    *(CFTypeRef *)out = board.replacement ? CFRetain(board.replacement) : NULL;
    return board.error;
}

#define sysctlnametomib lookup
#define sysctlbyname capture
#define getppid() 1
#define clock_gettime_nsec_np fakeClock
#define sleep delay
#define VTSessionCopyProperty property
#define main videoMain
#include "../runtime/q8b_video.c"
#undef main
#undef getppid

static void reset(unsigned seconds)
{
    memset(&board, 0, sizeof board);
    board.uptime = seconds;
}

static void success(unsigned row, const char *codec, int width, int height)
{
    char prefix[160];
    int n = snprintf(prefix, sizeof prefix,
        "[q8b-video] codec=%s width=%d height=%d frames=12 enc_hw=1 dec_hw=1 "
        "encoded=12 decoded=12 verified=12 bytes=", codec, width, height);
    assert(n > 0 && (size_t)n < sizeof prefix && !strncmp(board.rows[row], prefix, n));
    char *end;
    assert(strtoul(board.rows[row] + n, &end, 10) > 0);
    assert(!strcmp(end, " stage=done status=0 rc=0"));
}

static void cli(void)
{
    char *args[] = {"q8b-video", "--1080p", "--resume", NULL};
    reset(17);
    assert(videoMain(1, args) == 0);
    assert(board.uptime == 35 && board.count == 3 && board.checks == 8);
    success(0, "h264", 640, 480);
    success(1, "hevc", 640, 480);
    assert(!strcmp(board.rows[2], "[q8b-video] done=1 passed=2 total=2 rc=0"));

    reset(73);
    assert(videoMain(3, args) == 0);
    assert(board.uptime == 76 && board.count == 3);
    success(0, "h264", 1920, 1080);
    success(1, "hevc", 1920, 1080);

    reset(35);
    board.rejectRow = 1;
    assert(videoMain(1, args) == 1);
    assert(!strcmp(board.rows[2], "[q8b-video] done=1 passed=1 total=2 rc=1"));

    reset(35);
    board.missingEndpoint = true;
    assert(videoMain(1, args) == 1 && !board.count && !board.checks);
}

static void hardwareFailures(void)
{
    char *args[] = {"q8b-video", "--codec", "h264", NULL};
    int one = 1;
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberIntType, &one);
    assert(number);
    // Before submission and after draining, for each direction. CFNumber(1)
    // is deliberately the wrong type even though its numeric value is true.
    const CFTypeRef values[] = {kCFBooleanFalse, number, NULL, NULL};
    for (unsigned i = 0; i < 4; ++i) {
        reset(35);
        board.replaceCheck = i + 1;
        board.replacement = values[i];
        if (i == 3) board.error = kVTPropertyNotSupportedErr;
        assert(videoMain(3, args) == 1);
        assert(board.count == 2 && board.checks == board.replaceCheck);
        assert(strstr(board.rows[0], i < 2 ? " enc_hw=0 " : " enc_hw=1 dec_hw=0 "));
        assert(strstr(board.rows[0], i < 2 ? " stage=enc_hw " : " stage=dec_hw "));
        assert(strstr(board.rows[0], " rc=1"));
        assert(!strcmp(board.rows[1], "[q8b-video] done=1 passed=0 total=1 rc=1"));
    }
    CFRelease(number);
}

static struct trial trial(void)
{
    return (struct trial){.codec = kCMVideoCodecType_H264, .width = 640, .height = 480, .count = Frames, .fps = FPS,
                          .lock = OS_UNFAIR_LOCK_INIT};
}

static void checkSamples(void)
{
    reset(35);
    struct trial t = trial();
    CFDictionaryRef attrs = attributes(false);
    assert(attrs);
    encode(&t, attrs);
    assert(!t.status && t.encoded == Frames && t.enc_hw);
    CFRelease(attrs);

    CMSampleBufferRef sample = t.frames[0].sample;
    CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    int prefix = 0;
    assert(!CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, 0, NULL, NULL, NULL, &prefix));
    assert(prefix > 0 && prefix <= 4);
    uint8_t packet[6] = {0};
    packet[prefix - 1] = 2;
    packet[prefix] = 9; // An access unit delimiter alone.
    packet[prefix + 1] = 0x10;
    CMBlockBufferRef block = NULL;
    assert(!CMBlockBufferCreateWithMemoryBlock(NULL, packet, sizeof packet, kCFAllocatorNull, NULL,
                                              0, prefix + 2, 0, &block));
    assert(!containsPicture(format, block));
    packet[prefix - 1] = 3;
    packet[prefix] = 0x65; // A truncated IDR.
    assert(!containsPicture(format, block));
    CFRelease(block);

    struct trial duplicate = trial();
    encoded(&duplicate, &duplicate.frames[0], 0, 0, sample);
    encoded(&duplicate, &duplicate.frames[0], 0, 0, sample);
    assert(duplicate.encoded == 1 && duplicate.status == EEXIST);
    CFRelease(duplicate.frames[0].sample);

    struct trial wrongTime = trial(), dropped = trial(), empty = trial(), wrongCodec = trial();
    encoded(&wrongTime, &wrongTime.frames[1], 0, 0, sample);
    encoded(&dropped, &dropped.frames[0], 0, kVTEncodeInfo_FrameDropped, sample);
    encoded(&empty, &empty.frames[0], 0, 0, NULL);
    wrongCodec.codec = kCMVideoCodecType_HEVC;
    encoded(&wrongCodec, &wrongCodec.frames[0], 0, 0, sample);
    assert(wrongTime.status && dropped.status && empty.status && wrongCodec.status);
    for (unsigned i = 0; i < Frames; ++i) CFRelease(t.frames[i].sample);
}

static void checkPictures(void)
{
    struct trial t = trial();
    CVPixelBufferRef image = NULL;
    assert(!CVPixelBufferCreate(NULL, t.width, t.height,
        kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &image));
    for (unsigned i = 0; i < Frames; ++i) {
        assert(!pixels(&t, image, i, false));
        for (unsigned j = 0; j < Frames; ++j)
            assert((pixels(&t, image, j, true) == 0) == (i == j));
    }
    assert(!pixels(&t, image, 0, false));
    CMTime pts = presentation(&t, 0), duration = CMTimeMake(1, FPS);
    decoded(&t, &t.frames[0], 0, 0, image, pts, duration);
    decoded(&t, &t.frames[0], 0, 0, image, pts, duration);
    assert(t.status == EEXIST && t.decoded == 1 && t.verified == 1);
    struct trial stale = trial(), wrongTime = trial(), dropped = trial(), missingDuration = trial();
    decoded(&stale, &stale.frames[8], 0, 0, image, presentation(&t, 8), duration);
    decoded(&wrongTime, &wrongTime.frames[0], 0, 0, image, presentation(&t, 1), duration);
    decoded(&dropped, &dropped.frames[0], 0, kVTDecodeInfo_FrameDropped, image, pts, duration);
    decoded(&missingDuration, &missingDuration.frames[0], 0, 0, image, pts, kCMTimeInvalid);
    assert(stale.status && wrongTime.status && dropped.status && missingDuration.status);
    assert(!stale.verified && !wrongTime.verified && !dropped.verified && !missingDuration.verified);

    for (unsigned component = 0; component < 3; ++component) {
        assert(!pixels(&t, image, 0, false));
        assert(!CVPixelBufferLockBaseAddress(image, 0));
        unsigned plane = component != 0;
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
        size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
        for (unsigned y = 0; y < 80 / (1 + plane); ++y)
            for (unsigned x = component == 2; x < 80; x += 1 + plane)
                base[y * stride + x] = 0;
        assert(!CVPixelBufferUnlockBaseAddress(image, 0));
        assert(pixels(&t, image, 0, true) == EILSEQ);
    }
    CVPixelBufferRelease(image);
}

static struct trial uhdTrial(CMVideoCodecType codec)
{
    _Static_assert(UhdFrames == 600 && UhdFPS == 60 && Depth == 4, "4K60 probe profile");
    return (struct trial){.codec = codec, .width = 3840, .height = 2160, .count = UhdFrames,
                          .fps = UhdFPS, .lock = OS_UNFAIR_LOCK_INIT};
}

static void checkUhdTag(const struct trial *t, CVPixelBufferRef image, unsigned frame)
{
    // Read the chart independently of tile() so matching writer/reader bugs
    // cannot hide a truncated frame number or a missing codec bit.
    static const uint8_t firstBar[Depth] = {180, 145, 63, 28};
    assert(!CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    const uint8_t *luma = CVPixelBufferGetBaseAddressOfPlane(image, 0);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
    assert(luma[0] == firstBar[frame % Depth]);
    unsigned w = t->width / Columns, h = t->height / Rows;
    unsigned tag = 0;
    for (unsigned bit = 0; bit < 16; ++bit) {
        unsigned x = (bit % Columns) * w + w / 2;
        unsigned y = (4 + bit / Columns) * h + h / 2;
        uint8_t value = luma[y * stride + x];
        assert(value == 133 || value == 63);
        if (value == 63) tag |= 1u << bit;
    }
    assert(!CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly));
    unsigned prefix = t->codec == kCMVideoCodecType_HEVC ? 0xac00 : 0xa800;
    assert(tag == (prefix | (frame + 1)));
}

// The last tag bit stays set across every slot reuse. Alter one component
// in its 32x16 center or the rightmost quarter of the tile, then undo it.
static void shiftUhdPatch(CVPixelBufferRef image, unsigned component, bool center, int delta)
{
    unsigned width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
    unsigned w = width / Columns, h = height / Rows;
    unsigned span = center ? 32 : w / 4, lines = center ? 16 : h;
    unsigned left = center ? width - (w + span) / 2 : width - span;
    unsigned top = center ? height - (h + lines) / 2 : height - h;
    unsigned plane = component != 0;
    assert(!CVPixelBufferLockBaseAddress(image, 0));
    uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(image, plane);
    size_t stride = CVPixelBufferGetBytesPerRowOfPlane(image, plane);
    for (unsigned y = 0; y < lines / (1 + plane); ++y) {
        uint8_t *p = base + (top / (1 + plane) + y) * stride + left;
        for (unsigned x = component == 2; x < span; x += 1 + plane) p[x] += delta;
    }
    assert(!CVPixelBufferUnlockBaseAddress(image, 0));
}

static void checkUhdCoverage(const struct trial *t, CVPixelBufferRef image, unsigned frame)
{
    // Rotate Y, Cb and Cr each second so each sees both verification modes.
    unsigned component = (frame / UhdFPS) % 3;
    bool full = frame % UhdFPS == 0 || frame == t->count - 1;

    // The center alone exceeds the sampled limit, but barely affects the full tile.
    shiftUhdPatch(image, component, true, MaxError);
    assert(!pixels(t, image, frame, true));
    shiftUhdPatch(image, component, true, 1);
    assert(pixels(t, image, frame, true) == (full ? 0 : EILSEQ));
    shiftUhdPatch(image, component, true, -MaxError - 1);

    // A quarter of the tile at 4x the limit is still exactly in tolerance.
    shiftUhdPatch(image, component, false, 4 * MaxError);
    assert(!pixels(t, image, frame, true));
    shiftUhdPatch(image, component, false, 1);
    assert(pixels(t, image, frame, true) == (full ? EILSEQ : 0));
    shiftUhdPatch(image, component, false, -4 * MaxError - 1);
}

static void rejectUhdReplay(CMVideoCodecType codec, CVPixelBufferRef image, unsigned frame)
{
    struct trial t = uhdTrial(codec);
    decoded(&t, &t.frames[frame], 0, 0, image, presentation(&t, frame), CMTimeMake(1, UhdFPS));
    assert(t.status == EILSEQ && !strcmp(t.stage, "dec_pixels"));
    assert(t.decoded == 1 && !t.verified);
}

static void checkUhdPictures(CMVideoCodecType codec)
{
    struct trial t = uhdTrial(codec);
    unsigned last = t.count - 1;
    CMTime duration = CMTimeMake(1, UhdFPS);
    CVPixelBufferRef slots[Depth] = {};
    for (unsigned i = 0; i < Depth; ++i)
        assert(!CVPixelBufferCreate(NULL, t.width, t.height,
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, NULL, &slots[i]));

    for (unsigned i = 0; i < t.count; ++i) {
        CVPixelBufferRef image = slots[i % Depth];
        if (i == Depth) shiftUhdPatch(image, 0, true, MaxError + 1);
        assert(!pixels(&t, image, i, false));
        if (i == Depth) {
            // Repainting changed bits must leave the unchanged tag cell intact.
            assert(pixels(&t, image, i, true) == EILSEQ);
            shiftUhdPatch(image, 0, true, -MaxError - 1);
        }
        checkUhdTag(&t, image, i);
        checkUhdCoverage(&t, image, i);

        decoded(&t, &t.frames[i], 0, 0, image, CMTimeMake(UhdFPS + i, UhdFPS), duration);
        assert(!t.status && t.decoded == i + 1 && t.verified == i + 1);
        if (i == 0) {
            rejectUhdReplay(codec, image, Depth);
            rejectUhdReplay(codec, image, 256);
            rejectUhdReplay(codec, image, 512);
        }
        if (i + 256 == last) rejectUhdReplay(codec, image, last);
    }

    CVPixelBufferRef tail = slots[last % Depth];
    CMVideoCodecType other = codec == kCMVideoCodecType_HEVC ? kCMVideoCodecType_H264 : kCMVideoCodecType_HEVC;
    rejectUhdReplay(other, tail, last);
    decoded(&t, &t.frames[last], 0, 0, tail, presentation(&t, last), duration);
    assert(t.status == EEXIST && !strcmp(t.stage, "dec_duplicate"));
    assert(t.decoded == t.count && t.verified == t.count);
    for (unsigned i = 0; i < Depth; ++i) CVPixelBufferRelease(slots[i]);
}

int main(void)
{
    cli();
    hardwareFailures();
    checkSamples();
    checkPictures();
    checkUhdPictures(kCMVideoCodecType_H264);
    checkUhdPictures(kCMVideoCodecType_HEVC);
    puts("PASS q8b-video hardware round trips, console, hardware gates, sample timing, NV12 and synthetic 4K60");
    return 0;
}
