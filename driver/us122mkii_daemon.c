#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdatomic.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pthread.h>

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

#include "us122_shm.h"

#define VID_TASCAM      0x0644
#define PID_US122MKII   0x8021

#define EP_CAPTURE      0x81
#define EP_PLAYBACK     0x02

#define BYTES_PER_FRAME 6
#define MAX_PACKET_SIZE 78

#define NUM_URBS            8
#define MICROFRAMES_PER_URB 16  /* 2ms per URB (multiple of 8 for USB HS) */
#define MS_PER_URB          (MICROFRAMES_PER_URB / 8)

typedef struct {
    IOUSBInterfaceInterface300 **intf;
    UInt8 pipe;
    uint8_t buf[MICROFRAMES_PER_URB * MAX_PACKET_SIZE];
    IOUSBIsocFrame frames[MICROFRAMES_PER_URB];
} IsochUrb;

static volatile sig_atomic_t g_quit = 0;
static US122Shm *g_shm = NULL;

static volatile int g_streaming = 0;
static volatile int g_need_restart = 0;
static uint32_t g_current_rate = 48000;
static uint32_t g_accum = 0;
static UInt64 g_out_frame_cursor = 0;
static UInt64 g_in_frame_cursor = 0;
static int g_out_consecutive_errors = 0;
static int g_in_consecutive_errors = 0;

static void resync_frame_cursor(IOUSBInterfaceInterface300 **intf, UInt64 *cursor) {
    UInt64 busFrame = 0;
    AbsoluteTime atTime;
    if ((*intf)->GetBusFrameNumber(intf, &busFrame, &atTime) == kIOReturnSuccess) {
        if (*cursor < busFrame + 4 || *cursor > busFrame + 100) {
            *cursor = busFrame + 16;
        }
    }
}

static void handle_signal(int sig) {
    (void)sig;
    g_quit = 1;
    g_streaming = 0;
    CFRunLoopStop(CFRunLoopGetMain());
}

static int init_shm(void) {
    mode_t old_umask = umask(0);
    int fd = shm_open(US122_SHM_NAME, O_CREAT | O_RDWR, 0666);
    umask(old_umask);
    if (fd < 0) {
        perror("shm_open");
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0) {
        perror("fstat");
        close(fd);
        return -1;
    }
    if (st.st_size < (off_t)sizeof(US122Shm)) {
        if (ftruncate(fd, sizeof(US122Shm)) < 0) {
            perror("ftruncate");
            close(fd);
            return -1;
        }
    }
    fchmod(fd, 0666);

    void *ptr = mmap(NULL, sizeof(US122Shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) {
        perror("mmap");
        return -1;
    }

    g_shm = (US122Shm *)ptr;
    uint32_t existing_magic = atomic_load(&g_shm->magic);
    if (existing_magic != US122_SHM_MAGIC) {
        memset(g_shm, 0, sizeof(US122Shm));
        atomic_store(&g_shm->requested_rate, 48000);
        atomic_store(&g_shm->version, US122_SHM_VER);
        atomic_store(&g_shm->magic, US122_SHM_MAGIC);
    } else {
        uint32_t req = atomic_load(&g_shm->requested_rate);
        if (req != 44100 && req != 48000 && req != 88200 && req != 96000) {
            atomic_store(&g_shm->requested_rate, 48000);
        }
    }
    atomic_store(&g_shm->daemon_alive, 1);
    atomic_store(&g_shm->usb_connected, 0);
    return 0;
}

static inline int32_t float_to_s24(float x) {
    if (x > 1.0f) x = 1.0f;
    else if (x < -1.0f) x = -1.0f;
    return (int32_t)(x * 8388607.0f);
}

static inline float s24_to_float(const uint8_t *src) {
    int32_t v = (int32_t)((uint32_t)src[0] | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16));
    if (v & 0x800000) v |= ~0xFFFFFF;
    return (float)v * (1.0f / 8388608.0f);
}

static void fill_out_urb(IsochUrb *u) {
    uint32_t io_running = atomic_load_explicit(&g_shm->io_running, memory_order_relaxed);
    uint64_t wpos = atomic_load_explicit(&g_shm->out_write_pos, memory_order_acquire);
    uint64_t rpos = atomic_load_explicit(&g_shm->out_read_pos, memory_order_relaxed);

    /* Drift / latency guard: if CoreAudio is far ahead, catch up to ~384 frames (~8ms @ 48k) */
    if (wpos > rpos) {
        uint64_t avail = wpos - rpos;
        uint64_t max_buf = (g_current_rate >= 88200) ? 2048 : 1024;
        uint64_t target_buf = (g_current_rate >= 88200) ? 768 : 384;
        if (avail > max_buf) {
            rpos = wpos - target_buf;
            atomic_store_explicit(&g_shm->out_read_pos, rpos, memory_order_release);
        }
    } else if (rpos > wpos) {
        rpos = wpos;
        atomic_store_explicit(&g_shm->out_read_pos, rpos, memory_order_release);
    }

    uint8_t *p = u->buf;
    for (int i = 0; i < MICROFRAMES_PER_URB; i++) {
        g_accum += g_current_rate;
        uint32_t nframes = g_accum / 8000u;
        g_accum %= 8000u;
        uint32_t nbytes = nframes * BYTES_PER_FRAME;

        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = (UInt16)nbytes;
        u->frames[i].frActCount = 0;

        if (!io_running) {
            memset(p, 0, nbytes);
            p += nbytes;
            continue;
        }

        for (uint32_t f = 0; f < nframes; f++) {
            if (rpos < wpos) {
                uint32_t idx = (uint32_t)(rpos & US122_RING_MASK) * US122_CHANNELS;
                int32_t l = float_to_s24(g_shm->out_buf[idx]);
                int32_t r = float_to_s24(g_shm->out_buf[idx + 1]);
                p[0] = (uint8_t)(l & 0xFF);
                p[1] = (uint8_t)((l >> 8) & 0xFF);
                p[2] = (uint8_t)((l >> 16) & 0xFF);
                p[3] = (uint8_t)(r & 0xFF);
                p[4] = (uint8_t)((r >> 8) & 0xFF);
                p[5] = (uint8_t)((r >> 16) & 0xFF);
                rpos++;
            } else {
                memset(p, 0, 6);
                atomic_fetch_add_explicit(&g_shm->out_underruns, 1, memory_order_relaxed);
            }
            p += 6;
        }
    }

    if (io_running) {
        atomic_store_explicit(&g_shm->out_read_pos, rpos, memory_order_release);
    }
}

static void out_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsochUrb *u = (IsochUrb *)refcon;
    if (result == kIOReturnSuccess) {
        atomic_fetch_add_explicit(&g_shm->out_urbs_ok, 1, memory_order_relaxed);
        g_out_consecutive_errors = 0;
    } else {
        atomic_fetch_add_explicit(&g_shm->out_urbs_err, 1, memory_order_relaxed);
        g_out_consecutive_errors++;
        if (result == kIOReturnAborted || result == kIOReturnNoDevice || result == kIOReturnNotResponding || g_out_consecutive_errors > 20) {
            g_streaming = 0;
            CFRunLoopStop(CFRunLoopGetCurrent());
            return;
        }
        resync_frame_cursor(u->intf, &g_out_frame_cursor);
    }

    if (!g_streaming || g_quit) return;

    fill_out_urb(u);
    UInt64 fnum = g_out_frame_cursor;
    g_out_frame_cursor += MS_PER_URB;
    IOReturn kr = (*u->intf)->WriteIsochPipeAsync(u->intf, u->pipe, u->buf, fnum, MICROFRAMES_PER_URB, u->frames, out_callback, u);
    if (kr != kIOReturnSuccess) {
        atomic_fetch_add_explicit(&g_shm->out_urbs_err, 1, memory_order_relaxed);
        g_streaming = 0;
        CFRunLoopStop(CFRunLoopGetCurrent());
    }
}

static void in_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsochUrb *u = (IsochUrb *)refcon;
    if (result == kIOReturnSuccess || result == kIOReturnUnderrun) {
        atomic_fetch_add_explicit(&g_shm->in_urbs_ok, 1, memory_order_relaxed);
        g_in_consecutive_errors = 0;

        uint32_t io_running = atomic_load_explicit(&g_shm->io_running, memory_order_relaxed);
        if (io_running) {
            uint64_t wpos = atomic_load_explicit(&g_shm->in_write_pos, memory_order_relaxed);
            const uint8_t *p = u->buf;
            for (int i = 0; i < MICROFRAMES_PER_URB; i++) {
                IOReturn st = u->frames[i].frStatus;
                uint32_t act = u->frames[i].frActCount;
                if ((st == kIOReturnSuccess || st == kIOReturnUnderrun) &&
                    act >= BYTES_PER_FRAME && act <= MAX_PACKET_SIZE) {
                    uint32_t nframes = act / BYTES_PER_FRAME;
                    for (uint32_t f = 0; f < nframes; f++) {
                        uint32_t idx = (uint32_t)(wpos & US122_RING_MASK) * US122_CHANNELS;
                        g_shm->in_buf[idx]     = s24_to_float(p + f * 6);
                        g_shm->in_buf[idx + 1] = s24_to_float(p + f * 6 + 3);
                        wpos++;
                    }
                }
                p += MAX_PACKET_SIZE;
            }
            atomic_store_explicit(&g_shm->in_write_pos, wpos, memory_order_release);
        }
    } else {
        atomic_fetch_add_explicit(&g_shm->in_urbs_err, 1, memory_order_relaxed);
        g_in_consecutive_errors++;
        if (result == kIOReturnAborted || result == kIOReturnNoDevice || result == kIOReturnNotResponding || g_in_consecutive_errors > 20) {
            g_streaming = 0;
            CFRunLoopStop(CFRunLoopGetCurrent());
            return;
        }
        resync_frame_cursor(u->intf, &g_in_frame_cursor);
    }

    if (!g_streaming || g_quit) return;

    for (int i = 0; i < MICROFRAMES_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = MAX_PACKET_SIZE;
        u->frames[i].frActCount = 0;
    }
    UInt64 fnum = g_in_frame_cursor;
    g_in_frame_cursor += MS_PER_URB;
    IOReturn kr = (*u->intf)->ReadIsochPipeAsync(u->intf, u->pipe, u->buf, fnum, MICROFRAMES_PER_URB, u->frames, in_callback, u);
    if (kr != kIOReturnSuccess) {
        atomic_fetch_add_explicit(&g_shm->in_urbs_err, 1, memory_order_relaxed);
        g_streaming = 0;
        CFRunLoopStop(CFRunLoopGetCurrent());
    }
}

static IOReturn set_sample_rate(IOUSBDeviceInterface320 **dev, uint32_t rate) {
    UInt8 payload[3];
    switch (rate) {
        case 44100: payload[0] = 0x44; payload[1] = 0xAC; payload[2] = 0x00; break;
        case 48000: payload[0] = 0x80; payload[1] = 0xBB; payload[2] = 0x00; break;
        case 88200: payload[0] = 0x88; payload[1] = 0x58; payload[2] = 0x01; break;
        case 96000: payload[0] = 0x00; payload[1] = 0x77; payload[2] = 0x01; break;
        default: return kIOReturnBadArgument;
    }

    IOUSBDevRequestTO ctrl;
    memset(&ctrl, 0, sizeof(ctrl));
    ctrl.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBClass, kUSBEndpoint);
    ctrl.bRequest = 0x01;   /* UAC_SET_CUR */
    ctrl.wValue = 0x0100;   /* UAC_SAMPLING_FREQ_CONTROL */
    ctrl.wIndex = EP_CAPTURE;
    ctrl.wLength = 3;
    ctrl.pData = payload;
    ctrl.noDataTimeout = 1000;
    ctrl.completionTimeout = 1000;
    return (*dev)->DeviceRequestTO(dev, &ctrl);
}

static void watchdog_cb(CFRunLoopTimerRef timer, void *info) {
    (void)timer; (void)info;
    if (g_quit) {
        g_streaming = 0;
        CFRunLoopStop(CFRunLoopGetCurrent());
        return;
    }
    uint32_t req = atomic_load_explicit(&g_shm->requested_rate, memory_order_relaxed);
    if (req != g_current_rate && (req == 44100 || req == 48000 || req == 88200 || req == 96000)) {
        fprintf(stderr, "[us122d] Sample rate change requested: %u -> %u Hz\n", g_current_rate, req);
        g_need_restart = 1;
        g_streaming = 0;
        CFRunLoopStop(CFRunLoopGetCurrent());
    }
}

static int run_device_session(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) return -1;
    SInt32 vid = VID_TASCAM, pid = PID_US122MKII;
    CFNumberRef vidRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
    CFNumberRef pidRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vidRef);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pidRef);
    CFRelease(vidRef); CFRelease(pidRef);

    io_iterator_t iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) != KERN_SUCCESS) return -1;
    io_service_t svc = IOIteratorNext(iter);
    IOObjectRelease(iter);
    if (!svc) return 0; /* not connected yet */

    IOCFPlugInInterface **plugIn = NULL;
    SInt32 score = 0;
    IOReturn kr = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugIn, &score);
    IOObjectRelease(svc);
    if (kr != kIOReturnSuccess || !plugIn) return -1;

    IOUSBDeviceInterface320 **dev = NULL;
    HRESULT hr = (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plugIn)->Release(plugIn);
    if (hr || !dev) return -1;

    kr = (*dev)->USBDeviceOpen(dev);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[us122d] USBDeviceOpen failed: 0x%08x\n", kr);
        (*dev)->Release(dev);
        return -1;
    }

    (*dev)->SetConfiguration(dev, 1);

    IOUSBFindInterfaceRequest req = {
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare,
        kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare
    };
    io_iterator_t iiter = 0;
    (*dev)->CreateInterfaceIterator(dev, &req, &iiter);

    IOUSBInterfaceInterface300 **intf = NULL;
    io_service_t isvc;
    while ((isvc = IOIteratorNext(iiter))) {
        IOCFPlugInInterface **ip = NULL;
        if (IOCreatePlugInInterfaceForService(isvc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ip, &score) == kIOReturnSuccess && ip) {
            IOUSBInterfaceInterface300 **cand = NULL;
            if ((*ip)->QueryInterface(ip, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&cand) == 0 && cand) {
                UInt8 num = 0;
                (*cand)->GetInterfaceNumber(cand, &num);
                if (num == 1) {
                    intf = cand;
                    (*ip)->Release(ip);
                    IOObjectRelease(isvc);
                    break;
                }
                (*cand)->Release(cand);
            }
            (*ip)->Release(ip);
        }
        IOObjectRelease(isvc);
    }
    IOObjectRelease(iiter);

    if (!intf) {
        fprintf(stderr, "[us122d] Interface 1 not found\n");
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    kr = (*intf)->USBInterfaceOpen(intf);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "[us122d] USBInterfaceOpen failed: 0x%08x\n", kr);
        (*intf)->Release(intf);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    (*intf)->SetAlternateInterface(intf, 1);

    UInt8 numEps = 0, pipeIn = 0, pipeOut = 0;
    (*intf)->GetNumEndpoints(intf, &numEps);
    for (UInt8 p = 1; p <= numEps; p++) {
        UInt8 dir, num, xtype, interval;
        UInt16 maxPkt;
        if ((*intf)->GetPipeProperties(intf, p, &dir, &num, &xtype, &maxPkt, &interval) == kIOReturnSuccess) {
            UInt8 ep = num | (dir == kUSBIn ? 0x80 : 0x00);
            if (ep == EP_CAPTURE) pipeIn = p;
            if (ep == EP_PLAYBACK) pipeOut = p;
        }
    }

    if (!pipeIn || !pipeOut) {
        fprintf(stderr, "[us122d] Required pipes not found (in=%u out=%u)\n", pipeIn, pipeOut);
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }

    CFRunLoopSourceRef asyncSource = NULL;
    kr = (*intf)->CreateInterfaceAsyncEventSource(intf, &asyncSource);
    if (kr != kIOReturnSuccess || !asyncSource) {
        fprintf(stderr, "[us122d] CreateInterfaceAsyncEventSource failed: 0x%08x\n", kr);
        (*intf)->USBInterfaceClose(intf);
        (*intf)->Release(intf);
        (*dev)->USBDeviceClose(dev);
        (*dev)->Release(dev);
        return -1;
    }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), asyncSource, kCFRunLoopDefaultMode);

    CFRunLoopTimerRef watchdog = CFRunLoopTimerCreate(
        kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 0.1, 0.1, 0, 0, watchdog_cb, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), watchdog, kCFRunLoopDefaultMode);

    static IsochUrb outUrbs[NUM_URBS];
    static IsochUrb inUrbs[NUM_URBS];

    atomic_store(&g_shm->usb_connected, 1);
    fprintf(stderr, "[us122d] US-122mkII connected! (pipeIn=%u, pipeOut=%u)\n", pipeIn, pipeOut);

    while (!g_quit) {
        g_need_restart = 0;
        g_out_consecutive_errors = 0;
        g_in_consecutive_errors = 0;

        uint32_t target_rate = atomic_load(&g_shm->requested_rate);
        if (target_rate != 44100 && target_rate != 48000 && target_rate != 88200 && target_rate != 96000) {
            target_rate = 48000;
        }

        kr = set_sample_rate(dev, target_rate);
        if (kr != kIOReturnSuccess) {
            fprintf(stderr, "[us122d] set_sample_rate(%u) failed: 0x%08x\n", target_rate, kr);
            break;
        }
        g_current_rate = target_rate;
        g_accum = 0;
        atomic_store(&g_shm->active_rate, g_current_rate);
        fprintf(stderr, "[us122d] Streaming started at %u Hz\n", g_current_rate);

        UInt64 busFrame = 0;
        AbsoluteTime atTime;
        kr = (*intf)->GetBusFrameNumber(intf, &busFrame, &atTime);
        if (kr != kIOReturnSuccess) {
            fprintf(stderr, "[us122d] GetBusFrameNumber failed: 0x%08x\n", kr);
            break;
        }

        g_out_frame_cursor = busFrame + 30;
        g_in_frame_cursor = busFrame + 30;
        g_streaming = 1;

        int submit_failed = 0;
        for (int i = 0; i < NUM_URBS; i++) {
            outUrbs[i].intf = intf;
            outUrbs[i].pipe = pipeOut;
            fill_out_urb(&outUrbs[i]);
            UInt64 fnum = g_out_frame_cursor;
            g_out_frame_cursor += MS_PER_URB;
            kr = (*intf)->WriteIsochPipeAsync(intf, pipeOut, outUrbs[i].buf, fnum, MICROFRAMES_PER_URB, outUrbs[i].frames, out_callback, &outUrbs[i]);
            if (kr != kIOReturnSuccess) {
                fprintf(stderr, "[us122d] Initial WriteIsoch failed: 0x%08x\n", kr);
                submit_failed = 1;
                break;
            }

            inUrbs[i].intf = intf;
            inUrbs[i].pipe = pipeIn;
            for (int j = 0; j < MICROFRAMES_PER_URB; j++) {
                inUrbs[i].frames[j].frStatus = 0;
                inUrbs[i].frames[j].frReqCount = MAX_PACKET_SIZE;
                inUrbs[i].frames[j].frActCount = 0;
            }
            fnum = g_in_frame_cursor;
            g_in_frame_cursor += MS_PER_URB;
            kr = (*intf)->ReadIsochPipeAsync(intf, pipeIn, inUrbs[i].buf, fnum, MICROFRAMES_PER_URB, inUrbs[i].frames, in_callback, &inUrbs[i]);
            if (kr != kIOReturnSuccess) {
                fprintf(stderr, "[us122d] Initial ReadIsoch failed: 0x%08x\n", kr);
                submit_failed = 1;
                break;
            }
        }

        if (submit_failed) {
            g_streaming = 0;
            (*intf)->AbortPipe(intf, pipeOut);
            (*intf)->AbortPipe(intf, pipeIn);
            break;
        }

        CFRunLoopRun();

        g_streaming = 0;
        (*intf)->AbortPipe(intf, pipeOut);
        (*intf)->AbortPipe(intf, pipeIn);
        usleep(20000);

        if (!g_need_restart) {
            break;
        }
    }

    atomic_store(&g_shm->usb_connected, 0);
    fprintf(stderr, "[us122d] US-122mkII session ended.\n");

    CFRunLoopRemoveTimer(CFRunLoopGetCurrent(), watchdog, kCFRunLoopDefaultMode);
    CFRelease(watchdog);
    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), asyncSource, kCFRunLoopDefaultMode);
    CFRelease(asyncSource);

    (*intf)->USBInterfaceClose(intf);
    (*intf)->Release(intf);
    (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return 1;
}

int main(void) {
    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);

    /* Elevate thread QoS for low-jitter audio streaming */
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);

    if (init_shm() != 0) {
        return 1;
    }

    fprintf(stderr, "[us122d] Daemon started. Waiting for TASCAM US-122mkII (0x0644:0x8021)...\n");

    while (!g_quit) {
        int r = run_device_session();
        if (g_quit) break;
        if (r <= 0) {
            sleep(1);
        } else {
            usleep(500000);
        }
    }

    if (g_shm) {
        atomic_store(&g_shm->usb_connected, 0);
        atomic_store(&g_shm->daemon_alive, 0);
    }
    fprintf(stderr, "[us122d] Daemon exited cleanly.\n");
    return 0;
}
