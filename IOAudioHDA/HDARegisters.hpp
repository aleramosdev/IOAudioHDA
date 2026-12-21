//
//  HDARegisters.hpp
//  IOAudioHDA
//
//  Intel High Definition Audio controller registers, verbs and parameters
//  (Intel HDA specification rev 1.0a).
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#ifndef IOAudioHDA_HDARegisters_hpp
#define IOAudioHDA_HDARegisters_hpp

#include <stdint.h>

namespace hda {

// Controller registers (offsets in BAR0)
constexpr uint32_t kRegGCAP     = 0x00; // 16-bit global capabilities
constexpr uint32_t kRegVMIN     = 0x02; // 8-bit minor version
constexpr uint32_t kRegVMAJ     = 0x03; // 8-bit major version
constexpr uint32_t kRegGCTL     = 0x08; // 32-bit global control
constexpr uint32_t kRegSTATESTS = 0x0E; // 16-bit codec state change status
constexpr uint32_t kRegINTCTL   = 0x20; // 32-bit interrupt control
constexpr uint32_t kRegINTSTS   = 0x24; // 32-bit interrupt status
constexpr uint32_t kRegCORBCTL  = 0x4C; // 8-bit CORB control
constexpr uint32_t kRegRIRBCTL  = 0x5C; // 8-bit RIRB control
constexpr uint32_t kRegICOI     = 0x60; // 32-bit immediate command output
constexpr uint32_t kRegICII     = 0x64; // 32-bit immediate response input
constexpr uint32_t kRegICIS     = 0x68; // 16-bit immediate command status
constexpr uint32_t kRegDPLBASE  = 0x70; // 32-bit DMA position lower base address (bit 0 = enable)
constexpr uint32_t kRegDPUBASE  = 0x74; // 32-bit DMA position upper base address

constexpr uint32_t kGCTLReset        = 1u << 0; // CRST: 0 = in reset
constexpr uint32_t kINTCTLGlobal     = 1u << 31; // GIE
constexpr uint32_t kINTSTSGlobal     = 1u << 31; // GIS
constexpr uint32_t kINTSTSStreamMask = 0x3FFFFFFFu;
constexpr uint32_t kDPLBASEEnable    = 1u << 0;
constexpr uint8_t  kCORBCTLRun     = 1u << 1;
constexpr uint8_t  kRIRBCTLDMARun  = 1u << 1;
constexpr uint16_t kICISBusy       = 1u << 0; // ICB
constexpr uint16_t kICISValid      = 1u << 1; // IRV (write 1 to clear)
constexpr uint16_t kSTATESTSMask   = 0x7FFF;

// Stream descriptor registers (offsets from the stream base)
constexpr uint32_t kRegSDBase      = 0x80;  // first stream descriptor
constexpr uint32_t kSDSize         = 0x20;
constexpr uint32_t kSDCTL0         = 0x00;  // 8-bit: SRST, RUN, IOCE, FEIE, DEIE
constexpr uint32_t kSDCTL2         = 0x02;  // 8-bit: stream tag in bits 7:4
constexpr uint32_t kSDSTS          = 0x03;  // 8-bit status (write 1 to clear)
constexpr uint32_t kSDLPIB         = 0x04;  // 32-bit link position in buffer
constexpr uint32_t kSDCBL          = 0x08;  // 32-bit cyclic buffer length
constexpr uint32_t kSDLVI          = 0x0C;  // 16-bit last valid index
constexpr uint32_t kSDFIFOS        = 0x10;  // 16-bit FIFO size in bytes
constexpr uint32_t kSDFMT          = 0x12;  // 16-bit stream format
constexpr uint32_t kSDBDPL         = 0x18;  // 32-bit BDL address low
constexpr uint32_t kSDBDPU         = 0x1C;  // 32-bit BDL address high

constexpr uint8_t  kSDCTLReset     = 1u << 0;
constexpr uint8_t  kSDCTLRun       = 1u << 1;
constexpr uint8_t  kSDCTLIOCE      = 1u << 2;  // Interrupt On Completion Enable
constexpr uint8_t  kSDSTSBCIS      = 1u << 2;  // Buffer Completion Interrupt Status
constexpr uint8_t  kSDSTSClearAll  = 0x1C;  // BCIS | FIFOE | DESE

// Stream format: 48 kHz base, x1, /1, 16-bit, 2 channels
constexpr uint16_t kFormat48k16Stereo = 0x0011;
// Same with 24-bit samples (bits 6:4 = 011). The samples travel in 32-bit containers, the 24
// bits left-aligned, which is how HD Audio carries every sample larger than 16 bits.
constexpr uint16_t kFormat48k24Stereo = 0x0031;

// PCM size & rate capability bits (kParamPCMSupport 0x0A, Intel HDA spec 7.3.4.7)
constexpr uint32_t kPCMRate44k1     = 1u << 5;
constexpr uint32_t kPCMRate48k      = 1u << 6;
constexpr uint32_t kPCMRate88k2     = 1u << 7;
constexpr uint32_t kPCMRate96k      = 1u << 8;
constexpr uint32_t kPCMRate176k4    = 1u << 9;
constexpr uint32_t kPCMRate192k     = 1u << 10;
constexpr uint32_t kPCMBit16        = 1u << 17;
constexpr uint32_t kPCMBit20        = 1u << 18;
constexpr uint32_t kPCMBit24        = 1u << 19;
constexpr uint32_t kPCMDefault48k16 = kPCMRate48k | kPCMBit16;

struct SampleRateSpec {
    uint32_t rate;
    uint32_t capBit;
    uint16_t formatBits;
};

constexpr SampleRateSpec kSampleRateSpecs[] = {
    {  44100, kPCMRate44k1,  0x4000 },
    {  48000, kPCMRate48k,   0x0000 },
    {  88200, kPCMRate88k2,  0x4800 },
    {  96000, kPCMRate96k,   0x0800 },
    { 176400, kPCMRate176k4, 0x5800 },
    { 192000, kPCMRate192k,  0x1800 },
};
constexpr uint32_t kNumSampleRateSpecs = sizeof(kSampleRateSpecs) / sizeof(kSampleRateSpecs[0]);

inline uint16_t encodeHDAFormat(uint32_t sampleRate, uint32_t bitDepth, uint32_t channels) {
    if (channels < 1 || channels > 16) return 0;
    uint16_t rateBits = 0xFFFF;
    for (uint32_t i = 0; i < kNumSampleRateSpecs; i++) {
        if (kSampleRateSpecs[i].rate == sampleRate) {
            rateBits = kSampleRateSpecs[i].formatBits;
            break;
        }
    }
    if (rateBits == 0xFFFF) return 0;
    uint16_t sizeBits = 0;
    switch (bitDepth) {
        case 16: sizeBits = 0x1u << 4; break;
        case 20: sizeBits = 0x2u << 4; break;
        case 24: sizeBits = 0x3u << 4; break;
        case 32: sizeBits = 0x4u << 4; break;
        default: return 0;
    }
    return static_cast<uint16_t>(rateBits | sizeBits | ((channels - 1) & 0xFu));
}

// Intel PCI configuration registers
constexpr uint8_t  kPCITCSEL       = 0x44;  // traffic class select, bits 2:0
constexpr uint8_t  kPCIIntelCGCTL  = 0x48;  // clock gating control (Intel PCH)
constexpr uint8_t  kCGCTLMISCBDCGE = 1u << 6; // MISCBDCGE: cleared across reset on SKL/CML
constexpr uint8_t  kPCIIntelDEVC   = 0x78;  // device control (PCH/SCH)
constexpr uint16_t kDEVCNoSnoop    = 1u << 11;

// Verbs (12-bit verb, 8-bit payload)
constexpr uint32_t kVerbGetParameter     = 0xF00;
constexpr uint32_t kVerbGetConnListEntry = 0xF02;
constexpr uint32_t kVerbGetConfigDefault = 0xF1C;
constexpr uint32_t kVerbGetSubsystemID   = 0xF20;
constexpr uint32_t kVerbGetPowerState    = 0xF05;
constexpr uint32_t kVerbGetPinSense      = 0xF09;
constexpr uint32_t kVerbExecutePinSense  = 0x709;
constexpr uint32_t kPinSensePresence     = 1u << 31;
constexpr uint32_t kVerbSetConnectSelect = 0x701;
constexpr uint32_t kVerbSetPowerState    = 0x705;
constexpr uint32_t kVerbSetStreamChannel = 0x706;
constexpr uint32_t kVerbSetPinControl    = 0x707;
constexpr uint32_t kVerbSetEAPD          = 0x70C;
constexpr uint32_t kVerbGetGPIOData      = 0xF15;
constexpr uint32_t kVerbSetGPIOData      = 0x715;
constexpr uint32_t kVerbGetGPIOMask      = 0xF16;
constexpr uint32_t kVerbSetGPIOMask      = 0x716;
constexpr uint32_t kVerbGetGPIODir       = 0xF17;
constexpr uint32_t kVerbSetGPIODir       = 0x717;
constexpr uint32_t kVerbSetDigiConvert1  = 0x70D;   // digital converter control, low byte
constexpr uint32_t kVerbGetHDMIDipSize   = 0xF2E;   // payload 0x08: ELD buffer size
constexpr uint32_t kVerbGetHDMIELDData   = 0xF2F;   // payload: byte index; bit 31 = valid
constexpr uint32_t kVerbSetCvtChanCount  = 0x72D;   // converter channel count - 1
constexpr uint32_t kVerbSetHDMIDipIndex  = 0x730;
constexpr uint32_t kVerbSetHDMIDipData   = 0x731;
constexpr uint32_t kVerbSetHDMIDipXmit   = 0x732;
constexpr uint32_t kVerbSetHDMIChanSlot  = 0x734;   // HDMI channel slot: (slot << 4) | channel
constexpr uint32_t kVerbATISetChannelAllocation = 0x771;   // AMD HDMI codecs, vendor verbs
constexpr uint32_t kVerbATISetRampRate       = 0x770;   // AMD converter: ramp rate (get: 0xF70 on a pin = speaker allocation)
constexpr uint32_t kVerbATIGetSpeakerAlloc   = 0xF70;
constexpr uint32_t kVerbATISetMultichannel01   = 0x777;
constexpr uint32_t kVerbATISetMultichannel23   = 0x778;
constexpr uint32_t kVerbATISetMultichannel45   = 0x779;
constexpr uint32_t kVerbATISetMultichannel67   = 0x77A;
constexpr uint8_t  kDipSizeELDBuffer     = 0x08;
constexpr uint8_t  kDipXmitDisable       = 0x00;
constexpr uint8_t  kDipXmitBest          = 0xC0;
constexpr uint32_t kPinSenseELDValid     = 1u << 30;
constexpr uint32_t kVerbIntelGetVendor   = 0xF81;   // Intel HDMI vendor widget (node 0x08)
constexpr uint32_t kVerbIntelSetVendor   = 0x781;
constexpr uint32_t kIntelEnableAllPins   = 0x01;    // all pins and converters visible
constexpr uint32_t kVerbGetDeviceSelect  = 0xF35;   // DP 1.2 pins: which device (display pipe) the verbs address
constexpr uint32_t kVerbSetDeviceSelect  = 0x735;
constexpr uint8_t  kDigiConvertEnable    = 0x01;    // DigEn: S/PDIF output on

// Verbs (4-bit verb, 16-bit payload)
constexpr uint32_t kVerbSetConverterFormat = 0x2;
constexpr uint32_t kVerbSetAmpGainMute     = 0x3;
constexpr uint32_t kVerbSetProcCoef        = 0x4;  // Realtek vendor node 0x20
constexpr uint32_t kVerbSetCoefIndex       = 0x5;
constexpr uint32_t kVerbGetProcCoef        = 0xC00; // 12-bit verb for sendVerb()
constexpr uint16_t kAmpOutput  = 1u << 15;
constexpr uint16_t kAmpInput   = 1u << 14;
constexpr uint16_t kAmpLeft    = 1u << 13;
constexpr uint16_t kAmpRight   = 1u << 12;

constexpr uint8_t  kPinControlOut = 0x40;
constexpr uint8_t  kPinControlHP  = 0x80;
constexpr uint8_t  kPinControlIn  = 0x20;
constexpr uint8_t  kPinControlVRef80 = 0x04;
constexpr uint8_t  kEAPDEnable    = 0x02;

// Parameters
constexpr uint32_t kParamVendorID       = 0x00;
constexpr uint32_t kParamRevisionID     = 0x02;
constexpr uint32_t kParamNodeCount      = 0x04;
constexpr uint32_t kParamFunctionGroup  = 0x05;
constexpr uint32_t kParamWidgetCaps     = 0x09;
constexpr uint32_t kParamPCMSupport     = 0x0A;
constexpr uint32_t kPCMSupport24Bit     = 1u << 19;     // in the PCM sizes: 8, 16, 20, 24, 32 = bits 16 to 20
constexpr uint32_t kParamPinCaps        = 0x0C;
constexpr uint32_t kParamAmpInCaps      = 0x0D;
constexpr uint32_t kParamConnListLength = 0x0E;
constexpr uint32_t kParamGPIOCount      = 0x11;
constexpr uint32_t kParamAmpOutCaps     = 0x12;
constexpr uint32_t kAmpCapsMute         = 1u << 31;     // amplifier capabilities: the amp can mute
constexpr uint32_t kParamDeviceListLength = 0x15;  // DP 1.2 pins: number of devices - 1 (bits 0-5)

// Function group types
constexpr uint32_t kFunctionGroupAudio = 0x01;
constexpr uint32_t kFunctionGroupModem = 0x02;

// Audio widget capabilities
constexpr uint32_t kWidgetCapsConnList = 1u << 8;
constexpr uint32_t kWidgetCapsDigital  = 1u << 9;
constexpr uint32_t kWidgetCapsInAmp    = 1u << 1;
constexpr uint32_t kWidgetCapsOutAmp   = 1u << 2;
constexpr uint32_t kWidgetCapsAmpOverride = 1u << 3;
constexpr uint32_t kWidgetCapsFormatOverride = 1u << 4;   // the converter has its own PCM sizes and rates
constexpr uint32_t kWidgetCapsPowerCtrl = 1u << 10;

// Pin capabilities
constexpr uint32_t kPinCapsTrigger  = 1u << 1;   // presence detect needs Execute Pin Sense
constexpr uint32_t kPinCapsPresence = 1u << 2;
constexpr uint32_t kPinCapsOutput = 1u << 4;
constexpr uint32_t kPinCapsEAPD   = 1u << 16;
constexpr uint32_t kPinCapsHDMI   = 1u << 7;
constexpr uint32_t kPinCapsDP     = 1u << 24;
constexpr uint32_t kPinCapsInput  = 1u << 5;
constexpr uint32_t kPinCapsVRef80 = 1u << 12;

// Pin configuration default
inline uint32_t pinDevice(uint32_t config)       { return (config >> 20) & 0xF; }
inline uint32_t pinConnectivity(uint32_t config) { return (config >> 30) & 0x3; }
inline uint32_t pinConnectionType(uint32_t config) { return (config >> 16) & 0xF; }
constexpr uint32_t kPinConnectionDigital = 0x6;   // "other digital": digital microphones
constexpr uint32_t kPinDeviceLineOut   = 0x0;
constexpr uint32_t kPinDeviceSpeaker   = 0x1;
constexpr uint32_t kPinDeviceHPOut     = 0x2;
constexpr uint32_t kPinDeviceDigitalOut = 0x5;   // HDMI / DisplayPort
constexpr uint32_t kPinDeviceLineIn    = 0x8;
constexpr uint32_t kPinDeviceMicIn     = 0xA;
constexpr uint32_t kPinConnectivityJack  = 0x0;
constexpr uint32_t kPinConnectivityNone = 0x1;
inline uint32_t widgetType(uint32_t caps) { return (caps >> 20) & 0xF; }

constexpr uint32_t kWidgetAudioOut   = 0x0;
constexpr uint32_t kWidgetAudioIn    = 0x1;
constexpr uint32_t kWidgetMixer      = 0x2;
constexpr uint32_t kWidgetSelector   = 0x3;
constexpr uint32_t kWidgetPin        = 0x4;
constexpr uint32_t kWidgetPower      = 0x5;
constexpr uint32_t kWidgetVolumeKnob = 0x6;
constexpr uint32_t kWidgetBeep       = 0x7;
constexpr uint32_t kWidgetVendor     = 0xF;

} // namespace hda

#endif
