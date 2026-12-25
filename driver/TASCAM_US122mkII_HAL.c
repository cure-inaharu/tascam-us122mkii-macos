#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>

#include "us122_shm.h"

/* Object IDs */
enum {
    kObjectID_PlugIn                = kAudioObjectPlugInObject, /* 1 */
    kObjectID_Device                = 2,
    kObjectID_Stream_Input          = 3,
    kObjectID_Stream_Output         = 4,
    kObjectID_Volume_Output_Master  = 5,
    kObjectID_Mute_Output_Master    = 6,
};

#define kDevice_UID                 "TASCAM_US122MKII_USER_HAL_UID"
#define kDevice_ModelUID            "TASCAM_US122MKII_MODEL_UID"
#define kDevice_Name                "TASCAM US-122mkII"
#define kDevice_Manufacturer        "TASCAM"

#define kZeroTimeStampPeriod        512
#define kSafetyOffset               64
#define kVolume_MinDB               -96.0f
#define kVolume_MaxDB               0.0f

static const Float64 kSupportedRates[] = { 44100.0, 48000.0, 88200.0, 96000.0 };
#define kNumSupportedRates (sizeof(kSupportedRates) / sizeof(kSupportedRates[0]))

/* Plugin state */
static AudioServerPlugInHostRef gPlugIn_Host = NULL;
static pthread_mutex_t          gPlugIn_StateMutex = PTHREAD_MUTEX_INITIALIZER;
static UInt32                   gPlugIn_RefCount = 0;

static Float64                  gDevice_SampleRate = 48000.0;
static UInt32                   gDevice_IOClientCount = 0;
static UInt64                   gDevice_NumberTimeStamps = 0;
static UInt64                   gDevice_AnchorHostTime = 0;
static Float64                  gDevice_HostTicksPerFrame = 0.0;

static _Atomic float            gVolume_MasterScalar = 1.0f;
static _Atomic uint32_t         gMute_Master = 0;

static int                      gIn_Primed = 0;
static float                    gIn_LastL = 0.0f;
static float                    gIn_LastR = 0.0f;

static US122Shm                *gShm = NULL;

/* ========================================================================= */
/* Shared Memory Helpers                                                     */
/* ========================================================================= */

static void attach_shm(void) {
    if (gShm != NULL) return;
    int fd = shm_open(US122_SHM_NAME, O_RDWR, 0666);
    if (fd < 0) return;
    void *ptr = mmap(NULL, sizeof(US122Shm), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (ptr == MAP_FAILED) return;
    US122Shm *cand = (US122Shm *)ptr;
    if (atomic_load(&cand->magic) != US122_SHM_MAGIC) {
        munmap(ptr, sizeof(US122Shm));
        return;
    }
    gShm = cand;
    atomic_store(&gShm->requested_rate, (uint32_t)gDevice_SampleRate);
}

static void update_host_ticks_per_frame(void) {
    struct mach_timebase_info tb;
    mach_timebase_info(&tb);
    Float64 hostClockFreq = ((Float64)tb.denom / (Float64)tb.numer) * 1000000000.0;
    gDevice_HostTicksPerFrame = hostClockFreq / gDevice_SampleRate;
}

static float scalar_to_db(float s) {
    if (s <= 0.0f) return kVolume_MinDB;
    if (s >= 1.0f) return kVolume_MaxDB;
    return kVolume_MinDB + s * (kVolume_MaxDB - kVolume_MinDB);
}

static float db_to_scalar(float db) {
    if (db <= kVolume_MinDB) return 0.0f;
    if (db >= kVolume_MaxDB) return 1.0f;
    return (db - kVolume_MinDB) / (kVolume_MaxDB - kVolume_MinDB);
}

static float scalar_to_gain(float s) {
    if (s <= 0.0f) return 0.0f;
    if (s >= 1.0f) return 1.0f;
    float db = scalar_to_db(s);
    return powf(10.0f, db / 20.0f);
}

static AudioStreamBasicDescription make_asbd(Float64 rate) {
    AudioStreamBasicDescription asbd;
    memset(&asbd, 0, sizeof(asbd));
    asbd.mSampleRate       = rate;
    asbd.mFormatID         = kAudioFormatLinearPCM;
    asbd.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    asbd.mBytesPerPacket   = sizeof(Float32) * US122_CHANNELS;
    asbd.mFramesPerPacket  = 1;
    asbd.mBytesPerFrame    = sizeof(Float32) * US122_CHANNELS;
    asbd.mChannelsPerFrame = US122_CHANNELS;
    asbd.mBitsPerChannel   = 32;
    return asbd;
}

/* ========================================================================= */
/* Forward Declarations                                                      */
/* ========================================================================= */

static HRESULT  Driver_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface);
static ULONG    Driver_AddRef(void *inDriver);
static ULONG    Driver_Release(void *inDriver);
static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost);
static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID);
static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID);
static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo);
static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo);
static Boolean  Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress);
static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable);
static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize);
static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData);
static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData);
static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID);
static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed);
static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace);
static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);
static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer);
static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo);

static AudioServerPlugInDriverInterface gDriverInterface = {
    NULL,
    Driver_QueryInterface,
    Driver_AddRef,
    Driver_Release,
    Driver_Initialize,
    Driver_CreateDevice,
    Driver_DestroyDevice,
    Driver_AddDeviceClient,
    Driver_RemoveDeviceClient,
    Driver_PerformDeviceConfigurationChange,
    Driver_AbortDeviceConfigurationChange,
    Driver_HasProperty,
    Driver_IsPropertySettable,
    Driver_GetPropertyDataSize,
    Driver_GetPropertyData,
    Driver_SetPropertyData,
    Driver_StartIO,
    Driver_StopIO,
    Driver_GetZeroTimeStamp,
    Driver_WillDoIOOperation,
    Driver_BeginIOOperation,
    Driver_DoIOOperation,
    Driver_EndIOOperation
};

static AudioServerPlugInDriverInterface *gDriverInterfacePtr = &gDriverInterface;
static AudioServerPlugInDriverRef gDriverRef = &gDriverInterfacePtr;

/* ========================================================================= */
/* Factory & COM Boilerplate                                                 */
/* ========================================================================= */

void *TASCAM_US122mkII_Create(CFAllocatorRef inAllocator, CFUUIDRef inRequestedTypeUUID) {
    (void)inAllocator;
    if (CFEqual(inRequestedTypeUUID, kAudioServerPlugInTypeUUID)) {
        return gDriverRef;
    }
    return NULL;
}

static HRESULT Driver_QueryInterface(void *inDriver, REFIID inUUID, LPVOID *outInterface) {
    if (inDriver != gDriverRef || !outInterface) return kAudioHardwareBadObjectError;
    CFUUIDRef reqUUID = CFUUIDCreateFromUUIDBytes(NULL, inUUID);
    if (CFEqual(reqUUID, IUnknownUUID) || CFEqual(reqUUID, kAudioServerPlugInDriverInterfaceUUID)) {
        CFRelease(reqUUID);
        Driver_AddRef(inDriver);
        *outInterface = gDriverRef;
        return S_OK;
    }
    CFRelease(reqUUID);
    *outInterface = NULL;
    return E_NOINTERFACE;
}

static ULONG Driver_AddRef(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gPlugIn_StateMutex);
    UInt32 r = ++gPlugIn_RefCount;
    pthread_mutex_unlock(&gPlugIn_StateMutex);
    return r;
}

static ULONG Driver_Release(void *inDriver) {
    (void)inDriver;
    pthread_mutex_lock(&gPlugIn_StateMutex);
    UInt32 r = (gPlugIn_RefCount > 0) ? --gPlugIn_RefCount : 0;
    pthread_mutex_unlock(&gPlugIn_StateMutex);
    return r;
}

static OSStatus Driver_Initialize(AudioServerPlugInDriverRef inDriver, AudioServerPlugInHostRef inHost) {
    (void)inDriver;
    gPlugIn_Host = inHost;
    update_host_ticks_per_frame();
    attach_shm();
    return kAudioHardwareNoError;
}

static OSStatus Driver_CreateDevice(AudioServerPlugInDriverRef inDriver, CFDictionaryRef inDescription, const AudioServerPlugInClientInfo *inClientInfo, AudioObjectID *outDeviceObjectID) {
    (void)inDriver; (void)inDescription; (void)inClientInfo; (void)outDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Driver_DestroyDevice(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID) {
    (void)inDriver; (void)inDeviceObjectID;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus Driver_AddDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_RemoveDeviceClient(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, const AudioServerPlugInClientInfo *inClientInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_PerformDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeInfo;
    if (inChangeAction >= 44100 && inChangeAction <= 96000) {
        pthread_mutex_lock(&gPlugIn_StateMutex);
        gDevice_SampleRate = (Float64)inChangeAction;
        update_host_ticks_per_frame();
        if (gShm) {
            atomic_store(&gShm->requested_rate, (uint32_t)inChangeAction);
        }
        pthread_mutex_unlock(&gPlugIn_StateMutex);
    }
    return kAudioHardwareNoError;
}

static OSStatus Driver_AbortDeviceConfigurationChange(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt64 inChangeAction, void *inChangeInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inChangeAction; (void)inChangeInfo;
    return kAudioHardwareNoError;
}

/* ========================================================================= */
/* Property Dispatch                                                         */
/* ========================================================================= */

static Boolean Driver_HasProperty(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress) return false;

    switch (inObjectID) {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyManufacturer:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioPlugInPropertyDeviceList:
                case kAudioPlugInPropertyTranslateUIDToDevice:
                case kAudioPlugInPropertyResourceBundle:
                    return true;
                default: return false;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:
                case kAudioDevicePropertyTransportType:
                case kAudioDevicePropertyRelatedDevices:
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertyStreams:
                case kAudioObjectPropertyControlList:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyNominalSampleRate:
                case kAudioDevicePropertyAvailableNominalSampleRates:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyPreferredChannelsForStereo:
                case kAudioDevicePropertyPreferredChannelLayout:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                    return true;
                default: return false;
            }

        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    return true;
                default: return false;
            }

        case kObjectID_Volume_Output_Master:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyDecibelRange:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    return true;
                default: return false;
            }

        case kObjectID_Mute_Output_Master:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:
                case kAudioObjectPropertyOwner:
                case kAudioObjectPropertyOwnedObjects:
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue:
                    return true;
                default: return false;
            }
    }
    return false;
}

static OSStatus Driver_IsPropertySettable(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, Boolean *outIsSettable) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress || !outIsSettable) return kAudioHardwareIllegalOperationError;
    *outIsSettable = false;

    if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        *outIsSettable = true;
    } else if ((inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) &&
               (inAddress->mSelector == kAudioStreamPropertyVirtualFormat || inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        *outIsSettable = true;
    } else if (inObjectID == kObjectID_Volume_Output_Master &&
               (inAddress->mSelector == kAudioLevelControlPropertyScalarValue || inAddress->mSelector == kAudioLevelControlPropertyDecibelValue)) {
        *outIsSettable = true;
    } else if (inObjectID == kObjectID_Mute_Output_Master &&
               inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        *outIsSettable = true;
    }
    return kAudioHardwareNoError;
}

static OSStatus Driver_GetPropertyDataSize(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 *outDataSize) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !outDataSize) return kAudioHardwareIllegalOperationError;

    switch (inObjectID) {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:         *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:         *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyManufacturer:
                case kAudioPlugInPropertyResourceBundle:*outDataSize = sizeof(CFStringRef); return 0;
                case kAudioObjectPropertyOwnedObjects:
                case kAudioPlugInPropertyDeviceList:    *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioPlugInPropertyTranslateUIDToDevice: *outDataSize = sizeof(AudioObjectID); return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:         *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:         *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyName:
                case kAudioObjectPropertyManufacturer:
                case kAudioDevicePropertyDeviceUID:
                case kAudioDevicePropertyModelUID:      *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioObjectPropertyOwnedObjects:
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) *outDataSize = sizeof(AudioObjectID);
                    else if (inAddress->mScope == kAudioObjectPropertyScopeOutput) *outDataSize = 3 * sizeof(AudioObjectID);
                    else *outDataSize = 4 * sizeof(AudioObjectID);
                    return 0;
                case kAudioDevicePropertyStreams:
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput || inAddress->mScope == kAudioObjectPropertyScopeOutput)
                        *outDataSize = sizeof(AudioObjectID);
                    else
                        *outDataSize = 2 * sizeof(AudioObjectID);
                    return 0;
                case kAudioObjectPropertyControlList:
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) *outDataSize = 0;
                    else *outDataSize = 2 * sizeof(AudioObjectID);
                    return 0;
                case kAudioDevicePropertyRelatedDevices:*outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioDevicePropertyTransportType:
                case kAudioDevicePropertyClockDomain:
                case kAudioDevicePropertyDeviceIsAlive:
                case kAudioDevicePropertyDeviceIsRunning:
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                case kAudioDevicePropertyLatency:
                case kAudioDevicePropertySafetyOffset:
                case kAudioDevicePropertyIsHidden:
                case kAudioDevicePropertyZeroTimeStampPeriod:
                    *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyNominalSampleRate: *outDataSize = sizeof(Float64); return 0;
                case kAudioDevicePropertyAvailableNominalSampleRates:
                    *outDataSize = (UInt32)(kNumSupportedRates * sizeof(AudioValueRange)); return 0;
                case kAudioDevicePropertyPreferredChannelsForStereo:
                    *outDataSize = 2 * sizeof(UInt32); return 0;
                case kAudioDevicePropertyPreferredChannelLayout:
                    *outDataSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
                    return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:         *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:         *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyOwnedObjects:  *outDataSize = 0; return 0;
                case kAudioStreamPropertyIsActive:
                case kAudioStreamPropertyDirection:
                case kAudioStreamPropertyTerminalType:
                case kAudioStreamPropertyStartingChannel:
                case kAudioStreamPropertyLatency:       *outDataSize = sizeof(UInt32); return 0;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:*outDataSize = sizeof(AudioStreamBasicDescription); return 0;
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats:
                    *outDataSize = (UInt32)(kNumSupportedRates * sizeof(AudioStreamRangedDescription)); return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Volume_Output_Master:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:         *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:         *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyOwnedObjects:  *outDataSize = 0; return 0;
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:      *outDataSize = sizeof(UInt32); return 0;
                case kAudioLevelControlPropertyScalarValue:
                case kAudioLevelControlPropertyDecibelValue:
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    *outDataSize = sizeof(Float32); return 0;
                case kAudioLevelControlPropertyDecibelRange:
                    *outDataSize = sizeof(AudioValueRange); return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Mute_Output_Master:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                case kAudioObjectPropertyClass:         *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:         *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyOwnedObjects:  *outDataSize = 0; return 0;
                case kAudioControlPropertyScope:
                case kAudioControlPropertyElement:
                case kAudioBooleanControlPropertyValue: *outDataSize = sizeof(UInt32); return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus Driver_GetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)inDriver; (void)inClientProcessID;
    if (!inAddress || !outDataSize || !outData) return kAudioHardwareIllegalOperationError;

    switch (inObjectID) {
        case kObjectID_PlugIn:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioPlugInClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kAudioObjectUnknown; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyManufacturer:
                    *(CFStringRef *)outData = CFSTR(kDevice_Manufacturer); *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioPlugInPropertyResourceBundle:
                    *(CFStringRef *)outData = CFSTR(""); *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioObjectPropertyOwnedObjects:
                case kAudioPlugInPropertyDeviceList:
                    *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioPlugInPropertyTranslateUIDToDevice: {
                    AudioObjectID result = kAudioObjectUnknown;
                    if (inQualifierDataSize == sizeof(CFStringRef) && inQualifierData) {
                        CFStringRef uid = *(const CFStringRef *)inQualifierData;
                        if (uid && CFEqual(uid, CFSTR(kDevice_UID))) result = kObjectID_Device;
                    }
                    *(AudioObjectID *)outData = result;
                    *outDataSize = sizeof(AudioObjectID);
                    return 0;
                }
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Device:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioDeviceClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_PlugIn; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyName:
                    *(CFStringRef *)outData = CFSTR(kDevice_Name); *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioObjectPropertyManufacturer:
                    *(CFStringRef *)outData = CFSTR(kDevice_Manufacturer); *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioDevicePropertyDeviceUID:
                    *(CFStringRef *)outData = CFSTR(kDevice_UID); *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioDevicePropertyModelUID:
                    *(CFStringRef *)outData = CFSTR(kDevice_ModelUID); *outDataSize = sizeof(CFStringRef); return 0;
                case kAudioDevicePropertyTransportType:
                    *(UInt32 *)outData = kAudioDeviceTransportTypeUSB; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyRelatedDevices:
                    *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioDevicePropertyClockDomain:
                    *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyDeviceIsAlive:
                    *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyDeviceIsRunning:
                    pthread_mutex_lock(&gPlugIn_StateMutex);
                    *(UInt32 *)outData = (gDevice_IOClientCount > 0) ? 1 : 0;
                    pthread_mutex_unlock(&gPlugIn_StateMutex);
                    *outDataSize = sizeof(UInt32);
                    return 0;
                case kAudioDevicePropertyDeviceCanBeDefaultDevice:
                case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:
                    *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyLatency:
                    *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertySafetyOffset:
                    *(UInt32 *)outData = kSafetyOffset; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyIsHidden:
                    *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyZeroTimeStampPeriod:
                    *(UInt32 *)outData = kZeroTimeStampPeriod; *outDataSize = sizeof(UInt32); return 0;
                case kAudioDevicePropertyNominalSampleRate:
                    pthread_mutex_lock(&gPlugIn_StateMutex);
                    *(Float64 *)outData = gDevice_SampleRate;
                    pthread_mutex_unlock(&gPlugIn_StateMutex);
                    *outDataSize = sizeof(Float64);
                    return 0;
                case kAudioDevicePropertyAvailableNominalSampleRates: {
                    AudioValueRange *ranges = (AudioValueRange *)outData;
                    UInt32 count = inDataSize / sizeof(AudioValueRange);
                    if (count > kNumSupportedRates) count = kNumSupportedRates;
                    for (UInt32 i = 0; i < count; i++) {
                        ranges[i].mMinimum = kSupportedRates[i];
                        ranges[i].mMaximum = kSupportedRates[i];
                    }
                    *outDataSize = count * sizeof(AudioValueRange);
                    return 0;
                }
                case kAudioDevicePropertyPreferredChannelsForStereo: {
                    UInt32 *ch = (UInt32 *)outData;
                    ch[0] = 1; ch[1] = 2;
                    *outDataSize = 2 * sizeof(UInt32);
                    return 0;
                }
                case kAudioDevicePropertyPreferredChannelLayout: {
                    AudioChannelLayout *layout = (AudioChannelLayout *)outData;
                    memset(layout, 0, inDataSize);
                    layout->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
                    layout->mNumberChannelDescriptions = 2;
                    layout->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Left;
                    layout->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
                    *outDataSize = offsetof(AudioChannelLayout, mChannelDescriptions) + 2 * sizeof(AudioChannelDescription);
                    return 0;
                }
                case kAudioDevicePropertyStreams: {
                    AudioObjectID *ids = (AudioObjectID *)outData;
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        ids[0] = kObjectID_Stream_Input;
                        *outDataSize = sizeof(AudioObjectID);
                    } else if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                        ids[0] = kObjectID_Stream_Output;
                        *outDataSize = sizeof(AudioObjectID);
                    } else {
                        UInt32 n = inDataSize / sizeof(AudioObjectID);
                        if (n > 2) n = 2;
                        if (n >= 1) ids[0] = kObjectID_Stream_Input;
                        if (n >= 2) ids[1] = kObjectID_Stream_Output;
                        *outDataSize = n * sizeof(AudioObjectID);
                    }
                    return 0;
                }
                case kAudioObjectPropertyControlList: {
                    AudioObjectID *ids = (AudioObjectID *)outData;
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        *outDataSize = 0;
                    } else {
                        UInt32 n = inDataSize / sizeof(AudioObjectID);
                        if (n > 2) n = 2;
                        if (n >= 1) ids[0] = kObjectID_Volume_Output_Master;
                        if (n >= 2) ids[1] = kObjectID_Mute_Output_Master;
                        *outDataSize = n * sizeof(AudioObjectID);
                    }
                    return 0;
                }
                case kAudioObjectPropertyOwnedObjects: {
                    AudioObjectID *ids = (AudioObjectID *)outData;
                    UInt32 n = inDataSize / sizeof(AudioObjectID);
                    if (inAddress->mScope == kAudioObjectPropertyScopeInput) {
                        if (n >= 1) { ids[0] = kObjectID_Stream_Input; *outDataSize = sizeof(AudioObjectID); }
                        else *outDataSize = 0;
                    } else if (inAddress->mScope == kAudioObjectPropertyScopeOutput) {
                        AudioObjectID list[3] = { kObjectID_Stream_Output, kObjectID_Volume_Output_Master, kObjectID_Mute_Output_Master };
                        if (n > 3) n = 3;
                        memcpy(ids, list, n * sizeof(AudioObjectID));
                        *outDataSize = n * sizeof(AudioObjectID);
                    } else {
                        AudioObjectID list[4] = { kObjectID_Stream_Input, kObjectID_Stream_Output, kObjectID_Volume_Output_Master, kObjectID_Mute_Output_Master };
                        if (n > 4) n = 4;
                        memcpy(ids, list, n * sizeof(AudioObjectID));
                        *outDataSize = n * sizeof(AudioObjectID);
                    }
                    return 0;
                }
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Stream_Input:
        case kObjectID_Stream_Output: {
            int isInput = (inObjectID == kObjectID_Stream_Input);
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioObjectClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioStreamClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return 0;
                case kAudioStreamPropertyIsActive:
                    *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return 0;
                case kAudioStreamPropertyDirection:
                    *(UInt32 *)outData = isInput ? 1 : 0; *outDataSize = sizeof(UInt32); return 0;
                case kAudioStreamPropertyTerminalType:
                    *(UInt32 *)outData = kAudioStreamTerminalTypeLine; *outDataSize = sizeof(UInt32); return 0;
                case kAudioStreamPropertyStartingChannel:
                    *(UInt32 *)outData = 1; *outDataSize = sizeof(UInt32); return 0;
                case kAudioStreamPropertyLatency:
                    *(UInt32 *)outData = 0; *outDataSize = sizeof(UInt32); return 0;
                case kAudioStreamPropertyVirtualFormat:
                case kAudioStreamPropertyPhysicalFormat:
                    pthread_mutex_lock(&gPlugIn_StateMutex);
                    *(AudioStreamBasicDescription *)outData = make_asbd(gDevice_SampleRate);
                    pthread_mutex_unlock(&gPlugIn_StateMutex);
                    *outDataSize = sizeof(AudioStreamBasicDescription);
                    return 0;
                case kAudioStreamPropertyAvailableVirtualFormats:
                case kAudioStreamPropertyAvailablePhysicalFormats: {
                    AudioStreamRangedDescription *descs = (AudioStreamRangedDescription *)outData;
                    UInt32 count = inDataSize / sizeof(AudioStreamRangedDescription);
                    if (count > kNumSupportedRates) count = kNumSupportedRates;
                    for (UInt32 i = 0; i < count; i++) {
                        descs[i].mFormat = make_asbd(kSupportedRates[i]);
                        descs[i].mSampleRateRange.mMinimum = kSupportedRates[i];
                        descs[i].mSampleRateRange.mMaximum = kSupportedRates[i];
                    }
                    *outDataSize = count * sizeof(AudioStreamRangedDescription);
                    return 0;
                }
                default: return kAudioHardwareUnknownPropertyError;
            }
        }

        case kObjectID_Volume_Output_Master:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioLevelControlClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioVolumeControlClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return 0;
                case kAudioControlPropertyScope:
                    *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outDataSize = sizeof(UInt32); return 0;
                case kAudioControlPropertyElement:
                    *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return 0;
                case kAudioLevelControlPropertyScalarValue:
                    *(Float32 *)outData = atomic_load(&gVolume_MasterScalar); *outDataSize = sizeof(Float32); return 0;
                case kAudioLevelControlPropertyDecibelValue:
                    *(Float32 *)outData = scalar_to_db(atomic_load(&gVolume_MasterScalar)); *outDataSize = sizeof(Float32); return 0;
                case kAudioLevelControlPropertyDecibelRange: {
                    AudioValueRange *r = (AudioValueRange *)outData;
                    r->mMinimum = kVolume_MinDB; r->mMaximum = kVolume_MaxDB;
                    *outDataSize = sizeof(AudioValueRange);
                    return 0;
                }
                case kAudioLevelControlPropertyConvertScalarToDecibels:
                    *(Float32 *)outData = scalar_to_db(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
                case kAudioLevelControlPropertyConvertDecibelsToScalar:
                    *(Float32 *)outData = db_to_scalar(*(Float32 *)outData); *outDataSize = sizeof(Float32); return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }

        case kObjectID_Mute_Output_Master:
            switch (inAddress->mSelector) {
                case kAudioObjectPropertyBaseClass:
                    *(AudioClassID *)outData = kAudioBooleanControlClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyClass:
                    *(AudioClassID *)outData = kAudioMuteControlClassID; *outDataSize = sizeof(AudioClassID); return 0;
                case kAudioObjectPropertyOwner:
                    *(AudioObjectID *)outData = kObjectID_Device; *outDataSize = sizeof(AudioObjectID); return 0;
                case kAudioObjectPropertyOwnedObjects:
                    *outDataSize = 0; return 0;
                case kAudioControlPropertyScope:
                    *(AudioObjectPropertyScope *)outData = kAudioObjectPropertyScopeOutput; *outDataSize = sizeof(UInt32); return 0;
                case kAudioControlPropertyElement:
                    *(AudioObjectPropertyElement *)outData = kAudioObjectPropertyElementMain; *outDataSize = sizeof(UInt32); return 0;
                case kAudioBooleanControlPropertyValue:
                    *(UInt32 *)outData = atomic_load(&gMute_Master); *outDataSize = sizeof(UInt32); return 0;
                default: return kAudioHardwareUnknownPropertyError;
            }
    }
    return kAudioHardwareBadObjectError;
}

static OSStatus Driver_SetPropertyData(AudioServerPlugInDriverRef inDriver, AudioObjectID inObjectID, pid_t inClientProcessID, const AudioObjectPropertyAddress *inAddress, UInt32 inQualifierDataSize, const void *inQualifierData, UInt32 inDataSize, const void *inData) {
    (void)inDriver; (void)inClientProcessID; (void)inQualifierDataSize; (void)inQualifierData;
    if (!inAddress || !inData) return kAudioHardwareIllegalOperationError;

    if (inObjectID == kObjectID_Device && inAddress->mSelector == kAudioDevicePropertyNominalSampleRate) {
        if (inDataSize != sizeof(Float64)) return kAudioHardwareBadPropertySizeError;
        Float64 newRate = *(const Float64 *)inData;
        int valid = 0;
        for (size_t i = 0; i < kNumSupportedRates; i++) {
            if (newRate == kSupportedRates[i]) { valid = 1; break; }
        }
        if (!valid) return kAudioDeviceUnsupportedFormatError;

        if (newRate != gDevice_SampleRate && gPlugIn_Host) {
            gPlugIn_Host->RequestDeviceConfigurationChange(gPlugIn_Host, kObjectID_Device, (UInt64)newRate, NULL);
        }
        return kAudioHardwareNoError;
    }

    if ((inObjectID == kObjectID_Stream_Input || inObjectID == kObjectID_Stream_Output) &&
        (inAddress->mSelector == kAudioStreamPropertyVirtualFormat || inAddress->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        if (inDataSize != sizeof(AudioStreamBasicDescription)) return kAudioHardwareBadPropertySizeError;
        const AudioStreamBasicDescription *asbd = (const AudioStreamBasicDescription *)inData;
        int valid = 0;
        for (size_t i = 0; i < kNumSupportedRates; i++) {
            if (asbd->mSampleRate == kSupportedRates[i]) { valid = 1; break; }
        }
        if (!valid) return kAudioDeviceUnsupportedFormatError;
        if (asbd->mSampleRate != gDevice_SampleRate && gPlugIn_Host) {
            gPlugIn_Host->RequestDeviceConfigurationChange(gPlugIn_Host, kObjectID_Device, (UInt64)asbd->mSampleRate, NULL);
        }
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Volume_Output_Master) {
        if (inDataSize != sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
        float val = *(const Float32 *)inData;
        if (inAddress->mSelector == kAudioLevelControlPropertyScalarValue) {
            if (val < 0.0f) val = 0.0f;
            if (val > 1.0f) val = 1.0f;
            atomic_store(&gVolume_MasterScalar, val);
        } else if (inAddress->mSelector == kAudioLevelControlPropertyDecibelValue) {
            atomic_store(&gVolume_MasterScalar, db_to_scalar(val));
        } else {
            return kAudioHardwareUnknownPropertyError;
        }
        if (gPlugIn_Host) {
            AudioObjectPropertyAddress changed[2] = {
                { kAudioLevelControlPropertyScalarValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain },
                { kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain }
            };
            gPlugIn_Host->PropertiesChanged(gPlugIn_Host, kObjectID_Volume_Output_Master, 2, changed);
        }
        return kAudioHardwareNoError;
    }

    if (inObjectID == kObjectID_Mute_Output_Master && inAddress->mSelector == kAudioBooleanControlPropertyValue) {
        if (inDataSize != sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
        uint32_t m = (*(const UInt32 *)inData) ? 1 : 0;
        atomic_store(&gMute_Master, m);
        if (gPlugIn_Host) {
            AudioObjectPropertyAddress changed = { kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain };
            gPlugIn_Host->PropertiesChanged(gPlugIn_Host, kObjectID_Mute_Output_Master, 1, &changed);
        }
        return kAudioHardwareNoError;
    }

    return kAudioHardwareUnknownPropertyError;
}

/* ========================================================================= */
/* IO Operations                                                             */
/* ========================================================================= */

static OSStatus Driver_StartIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gPlugIn_StateMutex);
    attach_shm();
    if (gDevice_IOClientCount == 0) {
        gDevice_NumberTimeStamps = 0;
        gDevice_AnchorHostTime = mach_absolute_time();
        gIn_Primed = 0;
        gIn_LastL = 0.0f;
        gIn_LastR = 0.0f;
        if (gShm) {
            uint64_t outW = atomic_load(&gShm->out_write_pos);
            atomic_store(&gShm->out_read_pos, outW);
            uint64_t inW = atomic_load(&gShm->in_write_pos);
            atomic_store(&gShm->in_read_pos, inW);
            atomic_store(&gShm->requested_rate, (uint32_t)gDevice_SampleRate);
            atomic_store(&gShm->io_running, 1);
        }
    }
    gDevice_IOClientCount++;
    pthread_mutex_unlock(&gPlugIn_StateMutex);
    return kAudioHardwareNoError;
}

static OSStatus Driver_StopIO(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID) {
    (void)inDriver; (void)inClientID;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gPlugIn_StateMutex);
    if (gDevice_IOClientCount > 0) {
        gDevice_IOClientCount--;
        if (gDevice_IOClientCount == 0 && gShm) {
            atomic_store(&gShm->io_running, 0);
        }
    }
    pthread_mutex_unlock(&gPlugIn_StateMutex);
    return kAudioHardwareNoError;
}

static OSStatus Driver_GetZeroTimeStamp(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, Float64 *outSampleTime, UInt64 *outHostTime, UInt64 *outSeed) {
    (void)inDriver; (void)inClientID;
    if (inDeviceObjectID != kObjectID_Device) return kAudioHardwareBadObjectError;

    UInt64 now = mach_absolute_time();
    Float64 ticksPerPeriod = gDevice_HostTicksPerFrame * (Float64)kZeroTimeStampPeriod;
    UInt64 nextTime = gDevice_AnchorHostTime + (UInt64)((Float64)(gDevice_NumberTimeStamps + 1) * ticksPerPeriod);

    if (now >= nextTime) {
        gDevice_NumberTimeStamps = (UInt64)((Float64)(now - gDevice_AnchorHostTime) / ticksPerPeriod);
    }

    *outSampleTime = (Float64)(gDevice_NumberTimeStamps * kZeroTimeStampPeriod);
    *outHostTime   = gDevice_AnchorHostTime + (UInt64)((Float64)gDevice_NumberTimeStamps * ticksPerPeriod);
    *outSeed       = 1;
    return kAudioHardwareNoError;
}

static OSStatus Driver_WillDoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, Boolean *outWillDo, Boolean *outWillDoInPlace) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID;
    Boolean willDo = false;
    Boolean inPlace = true;
    switch (inOperationID) {
        case kAudioServerPlugInIOOperationReadInput:
        case kAudioServerPlugInIOOperationWriteMix:
            willDo = true;
            inPlace = true;
            break;
        default:
            break;
    }
    if (outWillDo) *outWillDo = willDo;
    if (outWillDoInPlace) *outWillDoInPlace = inPlace;
    return kAudioHardwareNoError;
}

static OSStatus Driver_BeginIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}

static OSStatus Driver_DoIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, AudioObjectID inStreamObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo, void *ioMainBuffer, void *ioSecondaryBuffer) {
    (void)inDriver; (void)inDeviceObjectID; (void)inStreamObjectID; (void)inClientID; (void)inIOCycleInfo; (void)ioSecondaryBuffer;
    if (!ioMainBuffer) return kAudioHardwareNoError;

    Float32 *buf = (Float32 *)ioMainBuffer;

    if (inOperationID == kAudioServerPlugInIOOperationWriteMix) {
        if (!gShm) return kAudioHardwareNoError;

        float gain = atomic_load_explicit(&gMute_Master, memory_order_relaxed)
                   ? 0.0f
                   : scalar_to_gain(atomic_load_explicit(&gVolume_MasterScalar, memory_order_relaxed));

        uint64_t wpos = atomic_load_explicit(&gShm->out_write_pos, memory_order_relaxed);
        for (UInt32 f = 0; f < inIOBufferFrameSize; f++) {
            uint32_t idx = (uint32_t)(wpos & US122_RING_MASK) * US122_CHANNELS;
            gShm->out_buf[idx]     = buf[f * 2]     * gain;
            gShm->out_buf[idx + 1] = buf[f * 2 + 1] * gain;
            wpos++;
        }
        atomic_store_explicit(&gShm->out_write_pos, wpos, memory_order_release);
    } else if (inOperationID == kAudioServerPlugInIOOperationReadInput) {
        if (!gShm) {
            memset(buf, 0, inIOBufferFrameSize * US122_CHANNELS * sizeof(Float32));
            return kAudioHardwareNoError;
        }

        uint64_t wpos = atomic_load_explicit(&gShm->in_write_pos, memory_order_acquire);
        uint64_t rpos = atomic_load_explicit(&gShm->in_read_pos, memory_order_relaxed);
        uint64_t max_buf = (gDevice_SampleRate >= 88200.0) ? 4096 : 2048;
        uint64_t target_buf = (gDevice_SampleRate >= 88200.0) ? 1536 : 768;

        if (wpos > rpos) {
            uint64_t avail = wpos - rpos;
            if (avail > max_buf) {
                rpos = wpos - target_buf;
                atomic_fetch_add_explicit(&gShm->in_overruns, 1, memory_order_relaxed);
            }
        } else if (rpos > wpos) {
            rpos = wpos;
        }

        if (!gIn_Primed) {
            if (wpos > rpos && (wpos - rpos) >= target_buf) {
                gIn_Primed = 1;
            } else {
                memset(buf, 0, inIOBufferFrameSize * US122_CHANNELS * sizeof(Float32));
                atomic_store_explicit(&gShm->in_read_pos, rpos, memory_order_release);
                return kAudioHardwareNoError;
            }
        }

        int underran = 0;
        for (UInt32 f = 0; f < inIOBufferFrameSize; f++) {
            if (rpos < wpos) {
                uint32_t idx = (uint32_t)(rpos & US122_RING_MASK) * US122_CHANNELS;
                gIn_LastL = gShm->in_buf[idx];
                gIn_LastR = gShm->in_buf[idx + 1];
                buf[f * 2]     = gIn_LastL;
                buf[f * 2 + 1] = gIn_LastR;
                rpos++;
            } else {
                /* Soft decay instead of hard zero-insertion on underrun */
                gIn_LastL *= 0.9f;
                gIn_LastR *= 0.9f;
                buf[f * 2]     = gIn_LastL;
                buf[f * 2 + 1] = gIn_LastR;
                underran = 1;
            }
        }
        if (underran) {
            gIn_Primed = 0;
        }
        atomic_store_explicit(&gShm->in_read_pos, rpos, memory_order_release);
    }

    return kAudioHardwareNoError;
}

static OSStatus Driver_EndIOOperation(AudioServerPlugInDriverRef inDriver, AudioObjectID inDeviceObjectID, UInt32 inClientID, UInt32 inOperationID, UInt32 inIOBufferFrameSize, const AudioServerPlugInIOCycleInfo *inIOCycleInfo) {
    (void)inDriver; (void)inDeviceObjectID; (void)inClientID; (void)inOperationID; (void)inIOBufferFrameSize; (void)inIOCycleInfo;
    return kAudioHardwareNoError;
}
