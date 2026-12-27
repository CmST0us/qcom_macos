// SPDX-License-Identifier: MIT
// Match the public 26C5035r kernel diagnostic across message-ring chunks.
// Keep only the prefix position and a bounded errno, never the line itself.
#pragma once

struct q8b_login_progress {
  unsigned matched, number, digits;
};

static inline unsigned q8b_apfs_progress(struct q8b_login_progress *state, unsigned char byte) {
  static const char marker[] = "apfs_keybag_create:3781: failed to add apfs unlock records range in nx keybag, err = ";
  if (state->matched < sizeof(marker) - 1) {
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
  *state = (struct q8b_login_progress){.matched = byte == marker[0]};
  return error;
}
