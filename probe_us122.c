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

static void dump_interfaces(IOUSBDeviceInterface320 **dev) {
    IOUSBFindInterfaceRequest req;
    req.bInterfaceClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceSubClass = kIOUSBFindInterfaceDontCare;
    req.bInterfaceProtocol = kIOUSBFindInterfaceDontCare;
    req.bAlternateSetting = kIOUSBFindInterfaceDontCare;

    io_iterator_t iter = 0;
    IOReturn kr = (*dev)->CreateInterfaceIterator(dev, &req, &iter);
    if (kr != kIOReturnSuccess) {
        fprintf(stderr, "CreateInterfaceIterator failed: 0x%08x\n", kr);
        return;
    }

    io_service_t intf_svc;
    while ((intf_svc = IOIteratorNext(iter))) {
        IOCFPlugInInterface **plugIn = NULL;
        SInt32 score = 0;
        kr = IOCreatePlugInInterfaceForService(intf_svc, kIOUSBInterfaceUserClientTypeID, kIOCFPlugInInterfaceID, &plugIn, &score);
        IOObjectRelease(intf_svc);
        if (kr != kIOReturnSuccess || !plugIn) continue;

        IOUSBInterfaceInterface300 **intf = NULL;
        HRESULT res = (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBInterfaceInterfaceID300), (LPVOID *)&intf);
        (*plugIn)->Release(plugIn);
        if (res || !intf) continue;

        UInt8 intfNum = 0, altSetting = 0, numEndpoints = 0, intfClass = 0, intfSub = 0, intfProto = 0;
        (*intf)->GetInterfaceNumber(intf, &intfNum);
        (*intf)->GetAlternateSetting(intf, &altSetting);
        (*intf)->GetInterfaceClass(intf, &intfClass);
        (*intf)->GetInterfaceSubClass(intf, &intfSub);
        (*intf)->GetInterfaceProtocol(intf, &intfProto);
        (*intf)->GetNumEndpoints(intf, &numEndpoints);

        printf("Interface %u (alt=%u, class=0x%02x, sub=0x%02x, proto=0x%02x, endpoints=%u)\n",
               intfNum, altSetting, intfClass, intfSub, intfProto, numEndpoints);

        if (intfNum == 1) {
            kr = (*intf)->USBInterfaceOpen(intf);
            if (kr != kIOReturnSuccess) {
                printf("  USBInterfaceOpen failed: 0x%08x\n", kr);
            } else {
                printf("  USBInterfaceOpen succeeded!\n");
                kr = (*intf)->SetAlternateInterface(intf, 1);
                printf("  SetAlternateInterface(1): 0x%08x\n", kr);
                (*intf)->GetNumEndpoints(intf, &numEndpoints);
                printf("  After alt=1, numEndpoints=%u\n", numEndpoints);
                for (UInt8 p = 1; p <= numEndpoints; p++) {
                    UInt8 dir, num, xferType, interval;
                    UInt16 maxPkt;
                    kr = (*intf)->GetPipeProperties(intf, p, &dir, &num, &xferType, &maxPkt, &interval);
                    if (kr == kIOReturnSuccess) {
                        UInt8 epAddr = num | (dir == kUSBIn ? 0x80 : 0x00);
                        printf("    Pipe %u: ep=0x%02x dir=%u type=%u maxPkt=%u interval=%u\n",
                               p, epAddr, dir, xferType, maxPkt, interval);
                    }
                }

                // Try setting sample rate to 48000 Hz
                UInt8 payload[3] = { 0x80, 0xBB, 0x00 };
                IOUSBDevRequestTO ctrlReq;
                memset(&ctrlReq, 0, sizeof(ctrlReq));
                ctrlReq.bmRequestType = USBmakebmRequestType(kUSBOut, kUSBClass, kUSBEndpoint);
                ctrlReq.bRequest = 0x01; // UAC_SET_CUR
                ctrlReq.wValue = 0x0100; // UAC_SAMPLING_FREQ_CONTROL
                ctrlReq.wIndex = 0x81;   // EP_CAPTURE
                ctrlReq.wLength = 3;
                ctrlReq.pData = payload;
                ctrlReq.noDataTimeout = 1000;
                ctrlReq.completionTimeout = 1000;

                kr = (*dev)->DeviceRequestTO(dev, &ctrlReq);
                printf("  SetRate(48000) DeviceRequestTO: 0x%08x (wLenDone=%u)\n", kr, (unsigned)ctrlReq.wLenDone);

                (*intf)->USBInterfaceClose(intf);
            }
        }
        (*intf)->Release(intf);
    }
    IOObjectRelease(iter);
}

int main(void) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBDeviceClassName);
    if (!match) {
        fprintf(stderr, "IOServiceMatching failed\n");
        return 1;
    }
    SInt32 vid = VID_TASCAM;
    SInt32 pid = PID_US122MKII;
    CFNumberRef vidRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &vid);
    CFNumberRef pidRef = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &pid);
    CFDictionarySetValue(match, CFSTR(kUSBVendorID), vidRef);
    CFDictionarySetValue(match, CFSTR(kUSBProductID), pidRef);
    CFRelease(vidRef);
    CFRelease(pidRef);

    io_iterator_t iter = 0;
    kern_return_t kr = IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "IOServiceGetMatchingServices failed: 0x%08x\n", kr);
        return 1;
    }

    int found = 0;
    io_service_t svc;
    while ((svc = IOIteratorNext(iter))) {
        found++;
        printf("Found US-122mkII service!\n");
        IOCFPlugInInterface **plugIn = NULL;
        SInt32 score = 0;
        kr = IOCreatePlugInInterfaceForService(svc, kIOUSBDeviceUserClientTypeID, kIOCFPlugInInterfaceID, &plugIn, &score);
        IOObjectRelease(svc);
        if (kr != kIOReturnSuccess || !plugIn) {
            fprintf(stderr, "IOCreatePlugInInterfaceForService failed: 0x%08x\n", kr);
            continue;
        }

        IOUSBDeviceInterface320 **dev = NULL;
        HRESULT res = (*plugIn)->QueryInterface(plugIn, CFUUIDGetUUIDBytes(kIOUSBDeviceInterfaceID320), (LPVOID *)&dev);
        (*plugIn)->Release(plugIn);
        if (res || !dev) {
            fprintf(stderr, "QueryInterface failed\n");
            continue;
        }

        kr = (*dev)->USBDeviceOpen(dev);
        if (kr != kIOReturnSuccess) {
            fprintf(stderr, "USBDeviceOpen failed: 0x%08x\n", kr);
        } else {
            printf("USBDeviceOpen succeeded!\n");
            UInt8 numConf = 0;
            (*dev)->GetNumberOfConfigurations(dev, &numConf);
            printf("Number of configurations: %u\n", numConf);
            if (numConf > 0) {
                IOUSBConfigurationDescriptorPtr confDesc = NULL;
                if ((*dev)->GetConfigurationDescriptorPtr(dev, 0, &confDesc) == kIOReturnSuccess && confDesc) {
                    printf("Setting configuration %u\n", confDesc->bConfigurationValue);
                    (*dev)->SetConfiguration(dev, confDesc->bConfigurationValue);
                }
            }
            dump_interfaces(dev);
            (*dev)->USBDeviceClose(dev);
        }
        (*dev)->Release(dev);
    }
    IOObjectRelease(iter);

    if (!found) {
        printf("US-122mkII (0x0644:0x8021) not found.\n");
    }
    return 0;
}
