//
//  IOAudioHDAEngine.hpp
//  IOAudioHDA
//
//  Output audio engine. Step 2b: plays through output stream descriptor 0
//  with a 2-entry BDL. No interrupts: a 5 ms timer reads the DMA position
//  (LPIB) and reports each buffer wrap to IOAudioFamily.
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#ifndef IOAudioHDA_IOAudioHDAEngine_hpp
#define IOAudioHDA_IOAudioHDAEngine_hpp

#include "IOAudioEngine.h"
#include "IOAudioControl.h"
#include "IOAudioSelectorControl.h"
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>

class IOAudioHDAController;

class IOAudioHDAEngine : public IOAudioEngine {
    OSDeclareDefaultStructors(IOAudioHDAEngine)

public:
    bool initWithController(IOAudioHDAController *controller, bool input, int group);
    void renameDataSource();              // the output's name changed: show it in the data source too
    void notifyDataSource(SInt32 value);  // the controller switched the data source (jack change)
    OSString *getLocalUniqueID() override;
    void restoreLevels();             // re-applies the current volume and mute (after wake)
    void resetIRQFallback() { irqFallback = false; irqMissStreak = 0; }
    void handleInterruptWrap(uint64_t now, uint32_t lpib);

    bool initHardware(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    IOReturn performAudioEngineStart() override;
    IOReturn performAudioEngineStop() override;
    UInt32 getCurrentSampleFrame() override;
    IOReturn performFormatChange(IOAudioStream *audioStream, const IOAudioStreamFormat *newFormat,
                                 const IOAudioSampleRate *newSampleRate) override;

    IOReturn clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame,
                               UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                               IOAudioStream *audioStream) override;
    IOReturn convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 firstSampleFrame,
                                 UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                                 IOAudioStream *audioStream) override;

private:
    IOAudioHDAController *controller {nullptr};
    bool input {false};
    int group {0};                // output group: 0 speakers, 1 headphones, 2 line out, 3+ other jacks
    uint8_t streamTag {1};
    // Sample format, from the controller: 16-bit, or 24-bit samples in 32-bit containers.
    uint16_t hdaFormat {0x0011};
    bool deepSamples {false};
    UInt32 currentSampleRate {48000};
    UInt32 currentBitDepth {16};
    uint32_t bytesPerFrame {4};
    UInt32 framesPerBuffer {8192};
    uint32_t maxBufferSize {0};
    uint32_t bufferSize {0};
    IOTimerEventSource *timer {nullptr};
    IOBufferMemoryDescriptor *dmaBuffer {nullptr};  // BDL page + sample buffer
    IODMACommand *dmaCommand {nullptr};
    uint64_t dmaAddress {0};                         // bus address of dmaBuffer
    uint8_t *sampleBuffer {nullptr};
    uint32_t lastFrame {0};
    uint64_t lastWrapTime {0};
    uint64_t minWrapIntervalAbs {0};
    bool running {false};
    bool irqActive {false};
    bool irqFallback {false};
    uint32_t irqMissStreak {0};
    uint32_t irqWrapCount {0};
    SInt32 volume {0};
    bool muted {false};
    // Outputs: left and right levels (balance), no main level.
    SInt32 leftLevel {0}, rightLevel {0};
    uint32_t levelSteps {0};
    bool hasBalance {false};
    // Outputs without a hardware amp (HDMI, DisplayPort): the level is applied to the samples.
    bool softwareVolume {false};
    bool softwareMute {false};      // the output amp cannot mute: mute is applied to the samples
    volatile SInt32 gainLeft {32768}, gainRight {32768};   // 32768 = 0 dB
    void applyLevels();

    IOAudioSelectorControl *dataSource {nullptr};

    bool createControls();
    void createDataSource();
    static IOReturn dataSourceChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue);
    static IOReturn volumeChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue);
    static IOReturn muteChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue);
    static IOReturn leftChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue);
    static IOReturn rightChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue);

    bool allocateDMA();
    void updateBDL();
    void updateLatency();
    void releaseDMA();
    bool resetStream();
    void stopStream();

    static void timerFired(OSObject *owner, IOTimerEventSource *sender);
    uint32_t readPositionFrames();
    void checkWrap();
};

#endif
