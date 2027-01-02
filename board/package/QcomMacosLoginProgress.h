// SPDX-License-Identifier: MIT
// Match the public 26C5035r kernel diagnostics across message-ring chunks.
// Keep only the prefix position and a bounded errno, never the line itself.
#pragma once

struct qcom_macos_login_progress {
  unsigned matched, number, digits;
};

static const char qcom_macos_apfs_create_marker[] =
    "apfs_keybag_create:3781: failed to add apfs unlock records range in nx keybag, err = ";
static const char qcom_macos_apfs_get_marker[] =
    "apfs_keybag_get:2822: failed to get apfs volume keybag, err = ";

static inline unsigned qcom_macos_apfs_progress(struct qcom_macos_login_progress *state, unsigned char byte,
                                         const char *marker) {
  if (marker[state->matched]) {
    if (byte == marker[state->matched]) ++state->matched;
    else state->matched = byte == marker[0];
    return 0;
  }
  if (byte >= '0' && byte <= '9' && state->digits < 3) {
    state->number = state->number * 10 + byte - '0';
    ++state->digits;
    return 0;
  }
  const unsigned error = (byte == '\n' || byte == '\r') && state->number <= 255 ? state->number : 0;
  *state = (struct qcom_macos_login_progress){.matched = byte == marker[0]};
  return error;
}

// The message ring may join fragments from different threads. Bind only a
// complete diagnostic, including its line ending, written by a single thread.
struct qcom_macos_volume_match {
  struct qcom_macos_login_progress create, get;
  uint64_t tid, start;
};

static inline unsigned qcom_macos_volume_byte(struct qcom_macos_volume_match *state, uint64_t tid,
                                       unsigned char byte, uint64_t ticks, bool *reading) {
  if (!tid || tid != state->tid) *state = (struct qcom_macos_volume_match){.tid = tid};
  if (!tid) return 0;
  unsigned create = qcom_macos_apfs_progress(&state->create, byte, qcom_macos_apfs_create_marker);
  unsigned get = qcom_macos_apfs_progress(&state->get, byte, qcom_macos_apfs_get_marker);
  if (state->create.matched == 1 && state->get.matched == 1) state->start = ticks;
  *reading = get != 0;
  return get ? get : create;
}

enum { VolumeEventLimit = 64, VolumeCreateReserve = 8 };

static inline bool qcom_macos_volume_room(unsigned count, bool reading) {
  return count < VolumeEventLimit - (reading ? VolumeCreateReserve : 0);
}

static inline bool qcom_macos_volume_within(uint64_t tid, uint64_t start, uint64_t current, uint64_t entered) {
  return tid == current && start > entered;
}

// Only BSD disk names may leave the storage boundary. Reject paths, labels
// and noncanonical suffixes instead of truncating them into valid names.
static inline const char *qcom_macos_disk_label(const char *name) {
  if (!name) return "-";
  if (!strncmp(name, "/dev/", 5)) name += 5;
  if (strncmp(name, "disk", 4)) return "-";
  const char *p = name + 4;
  for (unsigned part = 0; part < 2; ++part) {
    const char *digits = p;
    while (*p >= '0' && *p <= '9' && p - digits < 4) ++p;
    if (digits == p) return "-";
    if (!*p) return name;
    if (*p++ != 's') return "-";
  }
  return "-";
}
