#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBLib.h>

#define VID_TASCAM 0x0644
#define PID_US122MKII 0x8021

#define SAMPLE_RATE 48000
#define BYTES_PER_FRAME 6
#define MAX_PACKET_SIZE 78

#define NUM_URBS 4
#define MICROFRAMES_PER_URB 16  // 2ms per URB (must be multiple of 8 for HS)
#define MS_PER_URB (MICROFRAMES_PER_URB / 8)

typedef struct {
    IOUSBInterfaceInterface300 **intf;
    UInt8 pipe;
    int is_in;
    uint8_t buf[MICROFRAMES_PER_URB * MAX_PACKET_SIZE];
    IOUSBIsocFrame frames[MICROFRAMES_PER_URB];
    UInt64 next_frame;
    int urb_idx;
} IsochUrb;

static volatile int g_running = 1;
static uint64_t g_out_ok = 0, g_out_err = 0;
static uint64_t g_in_ok = 0, g_in_err = 0, g_in_bytes = 0;
static int32_t g_in_peak = 0;
static double g_phase = 0.0;
static UInt64 g_out_frame_cursor = 0;
static UInt64 g_in_frame_cursor = 0;

static void fill_out_urb(IsochUrb *u) {
    // 48000 Hz => 6 audio frames per 125us microframe = 36 bytes
    const int frames_per_uframe = 6;
    const int bytes_per_uframe = frames_per_uframe * BYTES_PER_FRAME;
    const double phase_inc = 2.0 * M_PI * 440.0 / (double)SAMPLE_RATE;

    // Pack contiguously for macOS WriteIsochPipeAsync
    uint8_t *p = u->buf;
    for (int i = 0; i < MICROFRAMES_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = bytes_per_uframe;
        u->frames[i].frActCount = 0;
        for (int f = 0; f < frames_per_uframe; f++) {
            double s = sin(g_phase) * 0.1; // -20 dBFS
            g_phase += phase_inc;
            if (g_phase >= 2.0 * M_PI) g_phase -= 2.0 * M_PI;
            int32_t v = (int32_t)(s * 8388607.0); // 24-bit signed
            // Left channel (S24_3LE)
            p[0] = (uint8_t)(v & 0xFF);
            p[1] = (uint8_t)((v >> 8) & 0xFF);
            p[2] = (uint8_t)((v >> 16) & 0xFF);
            // Right channel (S24_3LE)
            p[3] = (uint8_t)(v & 0xFF);
            p[4] = (uint8_t)((v >> 8) & 0xFF);
            p[5] = (uint8_t)((v >> 16) & 0xFF);
            p += 6;
        }
    }
}

static void out_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsochUrb *u = (IsochUrb *)refcon;
    if (result == kIOReturnSuccess) {
        g_out_ok++;
    } else {
        g_out_err++;
        if (g_out_err <= 5) fprintf(stderr, "OUT cb err: 0x%08x\n", result);
    }
    if (!g_running) return;

    fill_out_urb(u);
    UInt64 fnum = g_out_frame_cursor;
    g_out_frame_cursor += MS_PER_URB;
    IOReturn kr = (*u->intf)->WriteIsochPipeAsync(u->intf, u->pipe, u->buf, fnum, MICROFRAMES_PER_URB, u->frames, out_callback, u);
    if (kr != kIOReturnSuccess) {
        g_out_err++;
        if (g_out_err <= 5) fprintf(stderr, "WriteIsochPipeAsync err: 0x%08x\n", kr);
    }
}

static void in_callback(void *refcon, IOReturn result, void *arg0) {
    (void)arg0;
    IsochUrb *u = (IsochUrb *)refcon;
    if (result == kIOReturnSuccess) {
        g_in_ok++;
        uint8_t *p = u->buf;
        for (int i = 0; i < MICROFRAMES_PER_URB; i++) {
            uint32_t act = u->frames[i].frActCount;
            g_in_bytes += act;
            int nframes = act / BYTES_PER_FRAME;
            for (int f = 0; f < nframes; f++) {
                int32_t l = (int32_t)((uint32_t)p[f*6] | ((uint32_t)p[f*6+1] << 8) | ((uint32_t)p[f*6+2] << 16));
                if (l & 0x800000) l |= ~0xFFFFFF;
                if (l < 0) l = -l;
                if (l > g_in_peak) g_in_peak = l;
            }
            p += MAX_PACKET_SIZE;
        }
    } else {
        g_in_err++;
        if (g_in_err <= 5) fprintf(stderr, "IN cb err: 0x%08x\n", result);
    }
    if (!g_running) return;

    for (int i = 0; i < MICROFRAMES_PER_URB; i++) {
        u->frames[i].frStatus = 0;
        u->frames[i].frReqCount = MAX_PACKET_SIZE;
        u->frames[i].frActCount = 0;
    }
    UInt64 fnum = g_in_frame_cursor;
    g_in_frame_cursor += MS_PER_URB;
    IOReturn kr = (*u->intf)->ReadIsochPipeAsync(u->intf, u->pipe, u->buf, fnum, MICROFRAMES_PER_URB, u->frames, in_callback, u);
    if (kr != kIOReturnSuccess) {
        g_in_err++;
        if (g_in_err <= 5) fprintf(stderr, "ReadIsochPipeAsync err: 0x%08x\n", kr);
    }
}

static void stop_timer_cb(CFRunLoopTimerRef timer, void *info) {
    (void)timer; (void)info;
    g_running = 0;
    CFRunLoopStop(CFRunLoopGetCurrent());
}

int main(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    SInt32 vid = VID_TASCAM, pid = PID_US122MKII;
    CFNumberRef vidRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
    CFNumberRef pidRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vidRef);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pidRef);
    CFRelease(vidRef); CFRelease(pidRef);

    io_iterator_t iter = 0;
    IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
    io_service_t svc = IOIteratorNext(iter);
    IOObjectRelease(iter);
    if (!svc) { fprintf(stderr, "Device not found\n"); return 1; }

    IOCFPlugInInterface **plugIn = NULL;
    SInt32 score = 0;
    IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugIn, &score);
    IOObjectRelease(svc);

    IOUSBDeviceInterface320 **dev = NULL;
    (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
    (*plugIn)->Release(plugIn);

    if ((*dev)->USBDeviceOpen(dev) != kIOReturnSuccess) { fprintf(stderr, "USBDeviceOpen failed\n"); return 1; }
    (*dev)->SetConfiguration(dev, 1);

    IOUSBFindInterfaceRequest req = { kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare, kIOUSBFindInterfaceDontCare };
    io_iterator_t iiter = 0;
    (*dev)->CreateInterfaceIterator(dev, &req, &iiter);

    IOUSBInterfaceInterface300 **intf = NULL;
    io_service_t isvc;
    while ((isvc = IOIteratorNext(iiter))) {
        IOCFPlugInInterface **ip = NULL;
        IOCreatePlugInInterfaceForService(isvc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &ip, &score);
        IOObjectRelease(isvc);
        if (!ip) continue;
        IOUSBInterfaceInterface300 **cand = NULL;
        (*ip)->QueryInterface(ip, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&cand);
        (*ip)->Release(ip);
        if (!cand) continue;
        UInt8 num = 0;
        (*cand)->GetInterfaceNumber(cand, &num);
        if (num == 1) { intf = cand; break; }
        (*cand)->Release(cand);
    }
    IOObjectRelease(iiter);
    if (!intf) { fprintf(stderr, "Interface 1 not found\n"); return 1; }

    if ((*intf)->USBInterfaceOpen(intf) != kIOReturnSuccess) { fprintf(stderr, "USBInterfaceOpen failed\n"); return 1; }
    (*intf)->SetAlternateInterface(intf, 1);

    // Find pipe refs for 0x81 and 0x02
    UInt8 numEps = 0, pipeIn = 0, pipeOut = 0;
    (*intf)->GetNumEndpoints(intf, &numEps);
    for (UInt8 p = 1; p <= numEps; p++) {
        UInt8 dir, num, xtype, interval; UInt16 maxPkt;
        if ((*intf)->GetPipeProperties(intf, p, &dir, &num, &xtype, &maxPkt, &interval) == kIOReturnSuccess) {
            UInt8 ep = num | (dir == kUSBIn ? 0x80 : 0x00);
            if (ep == 0x81) pipeIn = p;
            if (ep == 0x02) pipeOut = p;
        }
    }
    printf("pipeIn=%u, pipeOut=%u\n", pipeIn, pipeOut);

    // Set 48000 Hz
    UInt8 payload[3] = { 0x80, 0xBB, 0x00 };
    IOUSBDevRequestTO ctrl = {0};
    ctrl.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBClass, kUSBEndpoint);
    ctrl.bRequest = 0x01; ctrl.wValue = 0x0100; ctrl.wIndex = 0x81;
    ctrl.wLength = 3; ctrl.pData = payload; ctrl.noDataTimeout = 1000; ctrl.completionTimeout = 1000;
    IOReturn kr = (*dev)->DeviceRequestTO(dev, &ctrl);
    printf("SetRate(48000): 0x%08x\n", kr);

    CFRunLoopSourceRef asyncSource = NULL;
    kr = (*intf)->CreateInterfaceAsyncEventSource(intf, &asyncSource);
    if (kr != kIOReturnSuccess) { fprintf(stderr, "CreateInterfaceAsyncEventSource failed: 0x%08x\n", kr); return 1; }
    CFRunLoopAddSource(CFRunLoopGetCurrent(), asyncSource, kCFRunLoopDefaultMode);

    UInt64 busFrame = 0;
    AbsoluteTime atTime;
    kr = (*intf)->GetBusFrameNumber(intf, &busFrame, &atTime);
    printf("Current busFrame=%llu (kr=0x%08x)\n", (unsigned long long)busFrame, kr);

    g_out_frame_cursor = busFrame + 30;
    g_in_frame_cursor = busFrame + 30;

    static IsochUrb outUrbs[NUM_URBS];
    static IsochUrb inUrbs[NUM_URBS];

    for (int i = 0; i < NUM_URBS; i++) {
        outUrbs[i].intf = intf; outUrbs[i].pipe = pipeOut; outUrbs[i].is_in = 0; outUrbs[i].urb_idx = i;
        fill_out_urb(&outUrbs[i]);
        UInt64 fnum = g_out_frame_cursor;
        g_out_frame_cursor += MS_PER_URB;
        kr = (*intf)->WriteIsochPipeAsync(intf, pipeOut, outUrbs[i].buf, fnum, MICROFRAMES_PER_URB, outUrbs[i].frames, out_callback, &outUrbs[i]);
        if (kr != kIOReturnSuccess) fprintf(stderr, "Initial WriteIsoch %d failed: 0x%08x\n", i, kr);

        inUrbs[i].intf = intf; inUrbs[i].pipe = pipeIn; inUrbs[i].is_in = 1; inUrbs[i].urb_idx = i;
        for (int j = 0; j < MICROFRAMES_PER_URB; j++) {
            inUrbs[i].frames[j].frStatus = 0;
            inUrbs[i].frames[j].frReqCount = MAX_PACKET_SIZE;
            inUrbs[i].frames[j].frActCount = 0;
        }
        fnum = g_in_frame_cursor;
        g_in_frame_cursor += MS_PER_URB;
        kr = (*intf)->ReadIsochPipeAsync(intf, pipeIn, inUrbs[i].buf, fnum, MICROFRAMES_PER_URB, inUrbs[i].frames, in_callback, &inUrbs[i]);
        if (kr != kIOReturnSuccess) fprintf(stderr, "Initial ReadIsoch %d failed: 0x%08x\n", i, kr);
    }

    printf("Streaming 440Hz tone & capturing for 2 seconds...\n");
    CFRunLoopTimerRef timer = CFRunLoopTimerCreate(kCFAllocatorDefault, CFAbsoluteTimeGetCurrent() + 2.0, 0, 0, 0, stop_timer_cb, NULL);
    CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
    CFRunLoopRun();
    CFRelease(timer);

    (*intf)->AbortPipe(intf, pipeOut);
    (*intf)->AbortPipe(intf, pipeIn);
    usleep(50000);

    printf("Results after 2s:\n");
    printf("  OUT: ok=%llu, err=%llu\n", (unsigned long long)g_out_ok, (unsigned long long)g_out_err);
    printf("  IN : ok=%llu, err=%llu, bytes=%llu (expected ~%d), peak=%d\n",
           (unsigned long long)g_in_ok, (unsigned long long)g_in_err,
           (unsigned long long)g_in_bytes, SAMPLE_RATE * 2 * BYTES_PER_FRAME, g_in_peak);

    CFRunLoopRemoveSource(CFRunLoopGetCurrent(), asyncSource, kCFRunLoopDefaultMode);
    CFRelease(asyncSource);
    (*intf)->USBInterfaceClose(intf);
    (*intf)->Release(intf);
    (*dev)->USBDeviceClose(dev);
    (*dev)->Release(dev);
    return 0;
}
