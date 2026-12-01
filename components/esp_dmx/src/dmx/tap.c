/* WIFIDMX: packet log of a receiving port. See dmx/include/tap.h. */
#include "dmx/include/tap.h"

#include <string.h>

#include "dmx/hal/include/timer.h"
#include "dmx/include/driver.h"
#include "dmx/include/service.h"

/* ---- the ring (the caller holds the port's spinlock) -------------------- */

/* The ring is bytes, records one after the other, wrapping at the end */
static void DMX_ISR_ATTR ring_put(dmx_tap_t *t, uint32_t at, const void *src,
                                  uint32_t n) {
  if (at >= t->cap) at -= t->cap;
  const uint32_t first = n < t->cap - at ? n : t->cap - at;
  memcpy(&t->ring[at], src, first);  // ROM memcpy: IRAM safe
  memcpy(t->ring, (const uint8_t *)src + first, n - first);
}

static void DMX_ISR_ATTR ring_get(const dmx_tap_t *t, uint32_t at, void *dst,
                                  uint32_t n) {
  if (at >= t->cap) at -= t->cap;
  const uint32_t first = n < t->cap - at ? n : t->cap - at;
  memcpy(dst, &t->ring[at], first);
  memcpy((uint8_t *)dst + first, t->ring, n - first);
}

static uint16_t DMX_ISR_ATTR ring_size_at(const dmx_tap_t *t, uint32_t at) {
  uint16_t size;
  ring_get(t, at, &size, sizeof(size));
  return size;
}

static void DMX_ISR_ATTR ring_drop_oldest(dmx_tap_t *t) {
  const uint16_t size = ring_size_at(t, t->rd);
  t->rd += size;
  if (t->rd >= t->cap) t->rd -= t->cap;
  t->used -= size;
  t->first_seq++;
}

/* ---- the packet on the line --------------------------------------------- */

void DMX_ISR_ATTR dmx_tap_begin(dmx_tap_t *t, uint32_t now) {
  if (t->ring == NULL) return;
  t->open = true;
  t->flags = 0;
  t->seen = 0;
  t->done_len = 0;
  t->err_at = 0;
  t->t_break = now;
  t->t_done = now;
  t->t_tail = now;
  t->t_last = now;
}

void DMX_ISR_ATTR dmx_tap_bytes(dmx_tap_t *t, int got, uint32_t now) {
  if (t->ring == NULL || !t->open || got <= t->seen) return;
  if (t->done_len > 0 && t->seen <= t->done_len && got > t->done_len) {
    t->t_tail = now;  // the first byte after the packet the driver had
  }
  t->seen = got;
  t->t_last = now;
}

void DMX_ISR_ATTR dmx_tap_done(dmx_tap_t *t, int len, uint32_t now) {
  if (t->ring == NULL || !t->open || t->done_len > 0 || len <= 0) return;
  t->done_len = len;
  t->t_done = now;
}

void DMX_ISR_ATTR dmx_tap_flag(dmx_tap_t *t, uint8_t flag, int at) {
  if (t->ring == NULL || !t->open) return;
  if ((flag & DMX_TAP_F_FRAMING) && !(t->flags & DMX_TAP_F_FRAMING)) {
    t->err_at = at;
  }
  t->flags |= flag;
}

void DMX_ISR_ATTR dmx_tap_close(dmx_tap_t *t, const uint8_t *data, int len,
                                uint8_t flags) {
  if (t->ring == NULL || !t->open) return;
  t->open = false;
  if (len < 0) len = 0;
  if (len > 0xFFFF) len = 0xFFFF;

  /* A break's null byte has a framing error, and it can be flagged (and end
  the packet) before the break is: that one is no error, and the packet ended
  at the break, short */
  int done_len = t->done_len;
  int err_at = t->err_at;
  flags |= t->flags;
  if ((flags & DMX_TAP_F_FRAMING) && err_at > len) {
    flags &= ~DMX_TAP_F_FRAMING;
    err_at = 0;
  }
  if (done_len > len) done_len = 0;

  const int sc = len > 0 ? data[0] : -1;
  if (sc == DMX_SC && done_len == len &&
      !(flags & (DMX_TAP_F_FRAMING | DMX_TAP_F_OVERFLOW)) && !t->levels) {
    t->levels_seen++;  // a whole level packet: counted only
    if (t->skipped < 0xFF) t->skipped++;
    return;
  }

  int keep;
  if (sc == RDM_SC || sc == RDM_PREAMBLE || sc == RDM_DELIMITER) {
    keep = DMX_TAP_KEEP_RDM;
  } else if (sc == DMX_SC) {
    keep = DMX_TAP_KEEP_LEVELS;
  } else {
    keep = DMX_TAP_KEEP_OTHER;
  }
  if (keep > len) keep = len;
  if (keep > DMX_PACKET_SIZE_MAX) keep = DMX_PACKET_SIZE_MAX;

  dmx_tap_record_t rec = {
      .size = (uint16_t)(sizeof(rec) + keep),
      .len = (uint16_t)len,
      .done_len = (uint16_t)done_len,
      .kept = (uint16_t)keep,
      .seq = t->next_seq,
      .t_break = t->t_break,
      .t_done = t->t_done,
      .t_tail = t->t_tail,
      .t_last = t->t_last,
      .err_at = (uint16_t)err_at,
      .flags = flags,
      .skipped = t->skipped,
  };
  if (rec.size > t->cap) return;
  while (t->cap - t->used < rec.size) ring_drop_oldest(t);
  const uint32_t wr = t->rd + t->used;
  ring_put(t, wr, &rec, sizeof(rec));
  ring_put(t, wr + sizeof(rec) >= t->cap ? wr + sizeof(rec) - t->cap
                                         : wr + sizeof(rec),
           data, (uint32_t)keep);
  t->used += rec.size;
  t->next_seq++;
  t->skipped = 0;
}

/* Not in IRAM: only dmx_tap_read() calls it */
size_t dmx_tap_copy(dmx_tap_t *t, uint32_t from_seq, void *dest, size_t size,
                    dmx_tap_info_t *info) {
  size_t copied = 0;
  uint32_t seq = t->first_seq;
  uint32_t at = t->rd;
  uint32_t left = t->used;
  /* Records before from_seq (sequence numbers compared as a difference, so
  this keeps working after 2^32 of them) */
  while (left > 0 && (int32_t)(from_seq - seq) > 0) {
    const uint16_t n = ring_size_at(t, at);
    at += n;
    if (at >= t->cap) at -= t->cap;
    left -= n;
    seq++;
  }
  while (left > 0) {
    const uint16_t n = ring_size_at(t, at);
    if (copied + n > size) break;
    ring_get(t, at, (uint8_t *)dest + copied, n);
    copied += n;
    at += n;
    if (at >= t->cap) at -= t->cap;
    left -= n;
    seq++;
  }
  if (info != NULL) {
    info->first_seq = t->first_seq;
    info->next_seq = seq;
    info->last_seq = t->next_seq - 1;
    info->levels_seen = t->levels_seen;
  }
  return copied;
}

/* ---- API ----------------------------------------------------------------- */

bool dmx_tap_start(dmx_port_t dmx_num, void *ring, size_t size) {
  DMX_CHECK(dmx_num < DMX_NUM_MAX, false, "dmx_num error");
  DMX_CHECK(ring != NULL && size >= 1024 && size <= 0x10000, false,
            "tap ring error");
  DMX_CHECK(dmx_driver_is_installed(dmx_num), false,
            "driver is not installed");
  dmx_driver_t *const driver = dmx_driver[dmx_num];
  dmx_tap_t fresh = {
      .ring = ring,
      .cap = (uint32_t)size,
      .first_seq = 1,
      .next_seq = 1,
  };
  taskENTER_CRITICAL(DMX_SPINLOCK(dmx_num));
  fresh.levels = driver->tap.levels;
  driver->tap = fresh;  // the first packet starts at the next break
  taskEXIT_CRITICAL(DMX_SPINLOCK(dmx_num));
  return true;
}

void dmx_tap_stop(dmx_port_t dmx_num) {
  if (dmx_num >= DMX_NUM_MAX || !dmx_driver_is_installed(dmx_num)) return;
  dmx_driver_t *const driver = dmx_driver[dmx_num];
  taskENTER_CRITICAL(DMX_SPINLOCK(dmx_num));
  driver->tap.ring = NULL;
  driver->tap.open = false;
  taskEXIT_CRITICAL(DMX_SPINLOCK(dmx_num));
}

void dmx_tap_levels(dmx_port_t dmx_num, bool levels) {
  if (dmx_num >= DMX_NUM_MAX || !dmx_driver_is_installed(dmx_num)) return;
  dmx_driver_t *const driver = dmx_driver[dmx_num];
  taskENTER_CRITICAL(DMX_SPINLOCK(dmx_num));
  driver->tap.levels = levels;
  taskEXIT_CRITICAL(DMX_SPINLOCK(dmx_num));
}

size_t dmx_tap_read(dmx_port_t dmx_num, uint32_t from_seq, void *dest,
                    size_t size, dmx_tap_info_t *info) {
  if (info != NULL) memset(info, 0, sizeof(*info));
  if (dmx_num >= DMX_NUM_MAX || !dmx_driver_is_installed(dmx_num) ||
      dest == NULL) {
    return 0;
  }
  dmx_driver_t *const driver = dmx_driver[dmx_num];
  const uint32_t now = (uint32_t)dmx_timer_get_micros_since_boot();
  size_t n = 0;
  taskENTER_CRITICAL(DMX_SPINLOCK(dmx_num));
  dmx_tap_t *const t = &driver->tap;
  if (t->ring != NULL) {
    /* The last packet on a line that went quiet: no break will end it */
    if (t->open && now - t->t_last >= DMX_TAP_QUIET_US) {
      const int head = driver->dmx.head;
      dmx_tap_close(t, driver->dmx.data, head < 0 ? 0 : head, DMX_TAP_F_QUIET);
    }
    n = dmx_tap_copy(t, from_seq, dest, size, info);
  }
  taskEXIT_CRITICAL(DMX_SPINLOCK(dmx_num));
  if (info != NULL) info->now = now;
  return n;
}
