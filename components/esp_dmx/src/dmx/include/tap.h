/**
 * @file dmx/include/tap.h
 * @brief WIFIDMX: packet log of a receiving port (the DMX tester's sniffer).
 *
 * While a log is on (dmx_tap_start()), the receive interrupt writes a record
 * of every packet on the line into a ring the caller provides: when its break
 * was seen, when the driver had all of it, the bytes that followed it without
 * a break of their own (RDM discovery replies have none), any framing error,
 * and the packet's first bytes (all of an RDM packet). Level packets (NULL
 * start code) that arrived whole are only counted, unless dmx_tap_levels()
 * asks for them too.
 *
 * A packet is logged when it ends: at the next break, or, on a line that has
 * gone quiet, when dmx_tap_read() finds it DMX_TAP_QUIET_US old.
 *
 * The ring is overwritten oldest first and reading takes nothing out: every
 * record has a number, and a reader asks for the records from the one after
 * the last it had. So any number of readers can follow the same log, and one
 * that falls behind can tell how many it missed.
 *
 * Times are microseconds since boot, the low 32 bits (they wrap every 71
 * minutes: use differences). They are taken in the interrupt, one byte time
 * (44 us) or so after the event.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "dmx/include/types.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DMX_TAP_F_FRAMING  0x01  /**< a byte had no stop bits (err_at says which) */
#define DMX_TAP_F_OVERFLOW 0x02  /**< the UART's buffer overflowed: bytes were lost */
#define DMX_TAP_F_QUIET    0x04  /**< ended by a quiet line, not by a break */

#define DMX_TAP_QUIET_US   50000 /**< a packet with no bytes for this long has ended */
#define DMX_TAP_KEEP_RDM   300   /**< bytes kept: RDM and discovery (all of them) */
#define DMX_TAP_KEEP_LEVELS 33   /**< ... level packets (start code + 32 slots) */
#define DMX_TAP_KEEP_OTHER 64    /**< ... other start codes (text, SIP, ...) */

/** One logged packet, followed in the ring by @c kept bytes of it */
typedef struct {
  uint16_t size;      /**< this record, header and bytes */
  uint16_t len;       /**< bytes after the break, start code first */
  uint16_t done_len;  /**< bytes when the driver had the whole packet; 0 = never
                           (the next break cut it short). Bytes after this
                           (len > done_len) came without a break: a discovery
                           reply, or a packet longer than the driver expected */
  uint16_t kept;      /**< bytes stored after this header: the first ones */
  uint32_t seq;       /**< record number, from 1 */
  uint32_t t_break;   /**< the break was seen */
  uint32_t t_done;    /**< the driver had done_len bytes (if done_len) */
  uint32_t t_tail;    /**< the first byte after done_len arrived (if len > done_len) */
  uint32_t t_last;    /**< the last byte arrived */
  uint16_t err_at;    /**< with DMX_TAP_F_FRAMING: the bad byte's index + 1 */
  uint8_t flags;      /**< DMX_TAP_F_* */
  uint8_t skipped;    /**< level packets counted, not logged, since the record
                           before (255 = that many or more) */
} dmx_tap_record_t;

typedef struct {
  uint32_t first_seq;    /**< the oldest record still in the ring (= next_seq when empty) */
  uint32_t next_seq;     /**< what the reader asks for next time */
  uint32_t last_seq;     /**< the newest record written (0 = none yet) */
  uint32_t levels_seen;  /**< whole level packets counted but not logged */
  uint32_t now;          /**< the time now, on the records' clock */
} dmx_tap_info_t;

/** Driver state of the log (service.h); everything under the port's spinlock */
typedef struct dmx_tap_t {
  uint8_t *ring;         /* NULL: the log is off */
  uint32_t cap;
  uint32_t rd, used;     /* the oldest record, and the bytes in use from there */
  uint32_t first_seq, next_seq;
  uint32_t levels_seen;
  uint8_t skipped;       /* ... of them since the last record */
  bool levels;           /* log whole level packets too */
  bool open;             /* a packet is arriving */
  uint8_t flags;
  int seen;              /* bytes of it seen so far */
  int done_len;
  int err_at;
  uint32_t t_break, t_done, t_tail, t_last;
} dmx_tap_t;

/* For the receive interrupt (dmx/hal/uart.c) and dmx_tap_read(). Each one
 * does nothing while the log is off or, but for dmx_tap_begin(), while no
 * packet is open. The caller holds the port's spinlock. */
void dmx_tap_begin(dmx_tap_t *t, uint32_t now);                /* a break */
void dmx_tap_bytes(dmx_tap_t *t, int got, uint32_t now);       /* got bytes of the packet so far */
void dmx_tap_done(dmx_tap_t *t, int len, uint32_t now);        /* the driver has it all */
void dmx_tap_flag(dmx_tap_t *t, uint8_t flag, int at);         /* DMX_TAP_F_*, at = byte index + 1 */
void dmx_tap_close(dmx_tap_t *t, const uint8_t *data, int len, uint8_t flags);
/* Copies whole records numbered @p from_seq on into @p dest */
size_t dmx_tap_copy(dmx_tap_t *t, uint32_t from_seq, void *dest, size_t size,
                    dmx_tap_info_t *info);

/**
 * @brief Starts the packet log of a receiving port.
 *
 * @param dmx_num The DMX port number.
 * @param ring Memory for the log, in internal RAM (the interrupt writes it).
 * It stays the caller's: free it after dmx_tap_stop().
 * @param size Its size: at least 1 KB.
 * @return true on success.
 */
bool dmx_tap_start(dmx_port_t dmx_num, void *ring, size_t size);

/** @brief Stops the log. The interrupt no longer touches the ring afterwards. */
void dmx_tap_stop(dmx_port_t dmx_num);

/** @brief Log whole level packets too (else they are only counted) */
void dmx_tap_levels(dmx_port_t dmx_num, bool levels);

/**
 * @brief Copies log records, oldest first, from record @p from_seq on (or the
 * oldest there is, if that one was overwritten already).
 *
 * @param dmx_num The DMX port number.
 * @param from_seq The first record wanted: 1, or the next_seq of the last call.
 * @param[out] dest Records (dmx_tap_record_t + bytes) one after the other.
 * @param size Its size. Only whole records are copied.
 * @param[out] info Where the log stands (may be NULL).
 * @return The bytes copied, 0 if none (or the log is off).
 */
size_t dmx_tap_read(dmx_port_t dmx_num, uint32_t from_seq, void *dest,
                    size_t size, dmx_tap_info_t *info);

#ifdef __cplusplus
}
#endif
