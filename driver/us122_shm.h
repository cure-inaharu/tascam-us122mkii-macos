#ifndef US122_SHM_H
#define US122_SHM_H

#include <stdint.h>
#include <stdatomic.h>

#define US122_SHM_NAME   "/tascam_us122mkii_v1"
#define US122_SHM_MAGIC  0x55533132u  /* "US12" */
#define US122_SHM_VER    1u

#define US122_CHANNELS   2
#define US122_RING_FRAMES 8192u
#define US122_RING_MASK   (US122_RING_FRAMES - 1u)

typedef struct {
    _Atomic uint32_t magic;
    _Atomic uint32_t version;
    _Atomic uint32_t daemon_alive;
    _Atomic uint32_t usb_connected;

    _Atomic uint32_t requested_rate;
    _Atomic uint32_t active_rate;
    _Atomic uint32_t io_running;
    _Atomic uint32_t reset_seq;

    /* CoreAudio -> USB (playback) */
    _Atomic uint64_t out_write_pos;
    _Atomic uint64_t out_read_pos;

    /* USB -> CoreAudio (capture) */
    _Atomic uint64_t in_write_pos;
    _Atomic uint64_t in_read_pos;

    /* Stats */
    _Atomic uint64_t out_urbs_ok;
    _Atomic uint64_t out_urbs_err;
    _Atomic uint64_t in_urbs_ok;
    _Atomic uint64_t in_urbs_err;
    _Atomic uint64_t out_underruns;
    _Atomic uint64_t in_overruns;

    /* Interleaved 2ch float32 samples */
    float out_buf[US122_RING_FRAMES * US122_CHANNELS];
    float in_buf[US122_RING_FRAMES * US122_CHANNELS];
} US122Shm;

#endif /* US122_SHM_H */
