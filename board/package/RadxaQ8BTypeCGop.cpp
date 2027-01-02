// SPDX-License-Identifier: BSD-2-Clause-Patent
// On a CPU-rendered desktop the inherited GOP surface never rotates. The
// connector worker is the sole writer of the two additional scanout paths.
#include "RadxaQ8BDpu.h"
#include "RadxaQ8BDpuPipe.h"
#include "RadxaQ8BPcieWindow.h"
#include "RadxaQ8BTypeCMirror.h"

namespace {
using Mirror = RadxaQ8BTypeCMirror;
Mirror mirrors[] = {Mirror(0), Mirror(1)};
RadxaQ8BPcieWindow mdss{}, pp{}, vbif{};
}

bool RadxaQ8BTypeCMirror::open() {
    constexpr unsigned base = 0x0ae00000;
    return mdss.open(base, 0x50000) && pp.open(base + ppWindow, 0x4000) &&
           vbif.open(base + vbifWindow, 0x4000);
}

uint32_t RadxaQ8BTypeCMirror::read(unsigned offset) {
    if (offset >= vbifWindow) return vbif.read(offset - vbifWindow);
    if (offset >= ppWindow) return pp.read(offset - ppWindow);
    return mdss.read(offset);
}

void RadxaQ8BTypeCMirror::write(unsigned offset, uint32_t value) {
    if (offset >= vbifWindow) vbif.write(offset - vbifWindow, value);
    else if (offset >= ppWindow) pp.write(offset - ppWindow, value);
    else mdss.write(offset, value);
}

void RadxaQ8BTypeCMirror::sleepMs() { IOSleep(1); }
void RadxaQ8BTypeCMirror::delay10us() { IODelay(10); }

extern "C" bool radxa_q8b_typec_mirror(unsigned index, bool enable) {
    if (index >= Mirror::count) return false;
    if (!enable) return mirrors[index].disable();
    RadxaQ8BDpuPipe pipe;
    if (!mdss.open(0x0ae00000, 0x50000) || !pipe.probe(mdss)) return false;
    IOSleep(35);
    return pipe.validate(mdss) && mirrors[index].enable(pipe.current);
}
