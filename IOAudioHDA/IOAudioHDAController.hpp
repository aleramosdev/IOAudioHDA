//
//  IOAudioHDAController.hpp
//  IOAudioHDA
//
//  HDA controller driver. Resets the controller, enumerates the codecs with
//  the Immediate Command interface, publishes the widget graph in the
//  IORegistry and creates an audio engine when an analog output path exists.
//
//  The codec is configured once at start; each engine (output, input) only
//  attaches its converter to its stream while running. Volume drives amps.
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#ifndef IOAudioHDA_IOAudioHDAController_hpp
#define IOAudioHDA_IOAudioHDAController_hpp

#include "IOAudioDevice.h"
#include "HDAOutputPlan.hpp"
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOLocks.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOFilterInterruptEventSource.h>
#include <libkern/OSAtomic.h>
#include <kern/thread_call.h>
#include <libkern/OSKextLib.h>

class IOAudioHDAEngine;

static_assert(hda::kMaxOutputs == 8, "dacUser has one initial value per output");


class IOAudioHDAController : public IOAudioDevice {
    OSDeclareDefaultStructors(IOAudioHDAController)
    friend class IOAudioHDAEngine;

public:
    IOService *probe(IOService *provider, SInt32 *score) override;
    bool initHardware(IOService *provider) override;
    IOReturn performPowerStateChange(IOAudioDevicePowerState oldPowerState,
                                     IOAudioDevicePowerState newPowerState,
                                     UInt32 *microsecondsUntilComplete) override;
    void stop(IOService *provider) override;
    void free() override;

    bool sendVerb(uint32_t codec, uint32_t node, uint32_t verb, uint32_t payload, uint32_t *response);
    bool sendVerb16(uint32_t codec, uint32_t node, uint32_t verb, uint32_t payload);

    // Used by the engines
    // Output groups: one device per output when split (0 speakers, 1 headphones, 2 line out,
    // 3 and up the other jacks), otherwise everything is group 0. Each output device has its
    // own stream descriptor.
    uint32_t streamBase(bool input, int group = 0) const {
        if (input) {
            uint32_t slot = (group >= 0 && group < hda::kMaxInputs) ? static_cast<uint32_t>(group) : 0;
            return inputStream + slot * hda::kSDSize;
        }
        return outputStream + streamSlot[group] * hda::kSDSize;
    }
    uint32_t streamIndex(bool input, int group = 0) const {
        uint32_t base = streamBase(input, group);
        return (base >= hda::kRegSDBase) ? (base - hda::kRegSDBase) / hda::kSDSize : 0;
    }
    bool usingHardwareInterrupts() const { return interruptSource != nullptr; }
    bool lowLatencyMode() const { return lowLatency; }
    uint32_t readStreamPosition(uint32_t sdIndex) const;
    uint32_t getConverterDelayFrames(bool input, int group) const;
    void attachStreamInterrupt(uint32_t sdIndex, IOAudioHDAEngine *eng);
    void detachStreamInterrupt(uint32_t sdIndex, IOAudioHDAEngine *eng);
    void startConverters(bool input, int group, uint8_t streamTag);
    void stopConverters(bool input, int group);
    uint32_t getPCMCaps(bool input, int group) const;
    void setConverterFormat(bool input, int group, uint16_t format);
    bool getVolumeRange(bool input, int group, uint32_t *numSteps, uint32_t *stepSize, uint32_t *offset) const;
    void setVolume(bool input, int group, uint32_t gain, bool mute);
    void setOutputLevels(int group, uint32_t left, uint32_t right, bool muteLeft, bool muteRight);
    const char *outputName(int group) const;        // name of one output (speakers, headphones...)
    const char *outputDeviceName(int group) const;  // name of the output device that plays it
    const char *inputName(int group = 0) const;     // input device name, in the language of iahda-lang=
    // One device per output: the device's only data source and its USB-Audio terminal type,
    // so macOS knows which device is the headphones (menu bar icon). False/0 otherwise.
    bool outputSource(int group, SInt32 *value, const char **name) const;
    bool inputSource(int group, SInt32 *value, const char **name) const;
    UInt32 outputTerminalType(int group) const;
    UInt32 inputTerminalType(int group) const;

    // Data sources: output = one per output found (speakers, line out, headphones),
    // input = built-in / external microphone. Fewer than 2 means no selector.
    uint32_t dataSources(bool input, SInt32 *values, const char **names, uint32_t max) const;
    SInt32 currentDataSource(bool input) const;
    SInt32 inputSourceValue(const char **name) const;   // the only input, named after its pin
    void selectDataSource(bool input, SInt32 value);
    bool onRadeonGraphics() const { return pciVendor == 0x1002; }
    // Whether every output amp of this device can mute. When one cannot (many DAC amps only have
    // gain steps), the hardware ignores the mute bit and the engine mutes the samples instead.
    bool outputCanMute(int group) const { return group >= 0 && group < hda::kMaxOutputs && volumeMuteCapable[group]; }
    // Stream format of an engine (hda::kFormat48k16Stereo or ...24Stereo): the same value goes to
    // the stream descriptor and to the converters, so the engine asks here and the codec setup
    // uses the same answer.
    uint16_t streamFormatFor(bool input, int group) const;
    bool supports24Bit(bool input, int group) const;
    void resetStreamPositionTracking(uint32_t sdIndex);

private:
    uint16_t pciVendor {0};
    uint32_t numInputStreams {0};
    uint32_t outputStream {0};          // register offset of output stream descriptor 0
    IOMapper *getDMAMapper() const { return dmaMapper; }
    uint32_t inputStream {0};           // register offset of input stream descriptor 0
    hda::InputPath inputPaths[hda::kMaxInputs] {};
    bool inputPathValid[hda::kMaxInputs] {};
    bool splitInputs {false};
    bool hotplugExternalMic {false};
    bool externalMicFollowsHeadphones {false};
    bool dellComboQuirk {false};
    bool ctiaCoefEnabled {false};
    bool lowLatency {false};
    bool externalMicPlugged {false};
    hda::OutputPath outputPaths[hda::kMaxOutputs] {};  // speaker, headphones, line out, other jacks
    bool outputPathValid[hda::kMaxOutputs] {};
    uint8_t outputKind[hda::kMaxOutputs] {};         // hda::OutputKind
    char outputNames[hda::kMaxOutputs][hda::kNameSize] {};
    const hda::Words *words {nullptr};                // language of the names (iahda-lang=), null = English
    const hda::Words &lang() const { return words ? *words : hda::englishWords(); }
    void chooseLanguage();
    bool outputDP[hda::kMaxOutputs] {};               // HDMI outputs: the display is DisplayPort
    int detectDigitalSinks(hda::DigitalSink *sinks);
    bool readELD(uint32_t codec, uint32_t pin, hda::DigitalSink *sink);
    void setupHDMI(int index);
    void setupHDMIPath(const hda::OutputPath &path, bool displayPort);
    // No display announced: one HDMI output plays on every declared HDMI pin. The first pin is
    // the output's own path; the other pins (and their converters) follow the same stream.
    uint8_t mirrorPins[hda::kMaxSinks][2] {};          // codec, pin
    int numMirrorPins {0};
    hda::OutputPath mirrorPaths[hda::kMaxSinks] {};
    int numMirrors {0};
    int mirrorGroup {-1};
    void setupMirrors(const hda::Codec *const *codecRefs);
    void enableIntelHDMICodec(uint32_t address, uint32_t vendorID);
    static uint32_t intelVendorNode(uint32_t vendorID);
    bool showIntelDisplayPins(uint32_t address, uint32_t node, uint32_t *before, uint32_t *after);
    void fixIntelDisplayConnections(hda::Codec *codec, OSArray *lines);
    void setupAMDChannels(uint32_t codecAddress, uint32_t dac, uint32_t pin);
    bool amdFramebufferHasDisplay(IOService *framebuffer) const;
    void enableAMDFramebufferAudio(IOService *framebuffer);
    void sendAudioInfoFrame(uint32_t codecAddress, uint32_t pin, bool displayPort);
    void enableDigitalPin(const hda::Codec *codec, const hda::Widget *pin);
    void prepareHDMIStream(int group);
    bool sameGraphics(IOService *framebuffer) const;
    bool pinIsDisplayPort(uint32_t codecAddress, uint32_t pin) const;
    uint32_t displayPortPins[16] {};                  // per codec: pins whose display is DisplayPort
    // The Intel graphics driver publishes, on each of its framebuffers, which port and display
    // pipe carry audio (audio-codec-info). The HDMI pin of that port is pointed at that pipe.
    IOTimerEventSource *displayTimer {nullptr};
    uint32_t displaySignature {0};
    void startDisplayWatch();
    static void displayTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void routeDisplayAudio();
    char monitorName[hda::kNameSize] {};              // Radeon: the display's name from its EDID
    bool monitorMissing {false};                      // a display is there but no name was found
    int findMonitorNames(char *out, size_t size, int *displaysSeen);
    int findRadeonDisplays(hda::DigitalSink *out, int max);
    void refreshMonitorName();
    const hda::OutputPath *hdmiPathForPin(uint32_t codec, uint32_t pin) const;
    char digitalTag[32] {};                           // PCI location when the controller has digital outputs only
public:
    const char *digitalOnlyTag() const { return digitalTag; }
private:
    static const char *codecManufacturer(uint32_t vendorID);
    int menuOrder[hda::kMaxOutputs] {};               // split mode: device order in the Sound menu
    int numMenuOutputs {0};

    // Amps that set the volume: output list (one per distinct DAC/via/pin) and one input amp
    struct VolumeNode { uint8_t codec; uint8_t node; bool inputAmp; uint8_t index; };
    VolumeNode volumeNodes[hda::kMaxOutputs][3] {};
    uint32_t numVolumeNodes[hda::kMaxOutputs] {};
    bool volumeMuteCapable[hda::kMaxOutputs] {};
    uint32_t volumeSteps[hda::kMaxOutputs] {}, volumeStepSize[hda::kMaxOutputs] {}, volumeOffset[hda::kMaxOutputs] {};
    // Sample size of each converter, decided once when the paths are known: 24 bits when the
    // converter says it can carry them and the output is analog, 16 bits otherwise.
    uint16_t outputFormat[hda::kMaxOutputs] {};
    uint16_t inputFormat[hda::kMaxInputs] { hda::kFormat48k16Stereo, hda::kFormat48k16Stereo };
    uint16_t converterFormat(const hda::Codec *codec, const hda::Widget *converter, bool digital);
    void chooseSampleFormats();
    bool splitOutputs {false};          // one audio device per output (speakers, headphones, line out)
    IOAudioHDAEngine *groupEngine[hda::kMaxOutputs] {};
    bool hotplugHeadphones {false};     // Headphones device exists only while plugged
    bool hotplugHDMI {false};           // HDMI devices exist only while a display with audio is connected
    uint32_t streamSlot[hda::kMaxOutputs] {};  // output stream descriptor used by each group
    int dacUser[hda::kMaxOutputs] { -1, -1, -1, -1, -1, -1, -1, -1 };  // group attached to each output's DAC
    VolumeNode inputVolumeNode[hda::kMaxInputs] {};
    bool hasInputVolume[hda::kMaxInputs] {};
    uint32_t inputSteps[hda::kMaxInputs] {}, inputStepSize[hda::kMaxInputs] {}, inputOffset[hda::kMaxInputs] {};
    IOAudioHDAEngine *inputEngines[hda::kMaxInputs] {};

    // Hardware DMA Position Buffer (DPIB) and MSI/IOC DMA interrupts
    static constexpr uint32_t kMaxStreams = 30;
    IOBufferMemoryDescriptor *posBuffer {nullptr};
    IODMACommand *posCommand {nullptr};
    uint64_t posBusAddress {0};
    volatile uint32_t *posEntries {nullptr};
    bool dpibEnabled {false};
    mutable bool dpibSeenNonZero[kMaxStreams] {};
    void setupPositionBuffer();
    void enablePositionBuffer();
    void disablePositionBuffer();
    void releasePositionBuffer();

    IOFilterInterruptEventSource *interruptSource {nullptr};
    uint32_t totalStreams {0};
    volatile uint32_t activeStreamIrqMask {0};
    volatile uint32_t streamIrqPendingMask {0};
    volatile uint32_t streamIrqSeq[kMaxStreams] {};
    volatile uint64_t streamIrqRawNow[kMaxStreams] {};
    volatile uint32_t streamIrqRawLpib[kMaxStreams] {};
    IOAudioHDAEngine *streamEngines[kMaxStreams] {};
    int8_t outputPinState[hda::kMaxOutputs] { -1, -1, -1, -1, -1, -1, -1, -1 };
    uint8_t outputDebounce[hda::kMaxOutputs] {};
    uint8_t micDebounce {0};
    uint8_t extMicDebounce {0};
    void setupInterrupts();
    static bool interruptFilter(OSObject *owner, IOFilterInterruptEventSource *sender);
    static void interruptOccurred(OSObject *owner, IOInterruptEventSource *sender, int count);

    // Saved Realtek BIOS GPIO + vendor COEF state from cold boot (restored after S3 power loss)
    bool hasSavedBootGPIO {false};
    uint32_t savedBootCodec {0};
    uint8_t savedGPIOMask {0};
    uint8_t savedGPIODir {0};
    uint8_t savedGPIOData {0};
    bool hasSavedBootCoefs {false};
    uint16_t savedBootCoefs[128] {};
    void saveCodecBootState();
    void restoreCodecBootState();
    void publishCodecDiag(const char *key);

    // Jack detection (polled)
    hda::InputPath micJackPath {};
    bool micSwitch {false}, micPlugged {false}, micJackActive {false};
    bool outputPresence[hda::kMaxOutputs] {};  // output pin reports plug presence
    bool outputPlugged[hda::kMaxOutputs] {};
    int activeOutput {-1};              // index in outputPaths of the only enabled output
    bool jackStateKnown {false};
    IOTimerEventSource *jackTimer {nullptr};

    IOPCIDevice *pciDevice {nullptr};
    IOMapper *dmaMapper {nullptr};
    bool pciOpened {false};
    IOMemoryMap *registerMap {nullptr};
    volatile uint8_t *registers {nullptr};
    IOLock *verbLock {nullptr};

    hda::Codec *codecs[hda::kMaxCodecs] {};
    uint32_t numCodecs {0};
    IOAudioHDAEngine *engine {nullptr};

    uint8_t  read8(uint32_t offset) const;
    uint16_t read16(uint32_t offset) const;
    uint32_t read32(uint32_t offset) const;
    void     write8(uint32_t offset, uint8_t value);
    void     write16(uint32_t offset, uint16_t value);
    void     write32(uint32_t offset, uint32_t value);

    void setState(const char *state);
    bool resetController(uint16_t *codecMask);
    void restoreAfterWake();
    void quietOutputs();
    bool getParameter(uint32_t codec, uint32_t node, uint32_t parameter, uint32_t *value);
    bool sendCommand(uint32_t command, uint32_t *response);
    void applyIntelSettings();

    const hda::Codec *findCodec(uint32_t address) const;
    uint32_t ampOffset(const hda::Codec *codec, const hda::Widget *widget, bool output);
    bool isDigitalMic(const hda::Widget *pin) const;
    static uint32_t boostStep(uint32_t caps, uint32_t maxQuarterDb);
    void setPowerD0(const hda::Codec *codec, const hda::Widget *widget);
    void unmuteOutputAmp(const hda::Codec *codec, const hda::Widget *widget);
    void configurePath(const hda::OutputPath &path, uint16_t format, bool headphones, bool digital);
    void setupOutputs();
    void addVolumeNode(const hda::OutputPath &path, int group);
    int groupOf(int index) const { return splitOutputs ? index : 0; }
    bool sameDAC(int a, int b) const {
        return outputPaths[a].codec == outputPaths[b].codec && outputPaths[a].dac == outputPaths[b].dac;
    }
    bool dacShared(int index) const;
    void applySplitRoute();
    void setOutputPin(int index, bool on);
    void disableUnusedPins();
    void setupMicJack();
    void applyRealtekHeadsetCoef(uint32_t codecAddress, bool enable);
    bool readPresence(uint32_t codec, uint32_t node, bool trigger);
    void applyOutputRoute(int index);
    int autoOutput() const;
    SInt32 outputSourceValue(int index) const;
    void applyInputRoute(bool jack);
    void startJackDetection();
    static void jackTimerFired(OSObject *owner, IOTimerEventSource *sender);
    void pollJacks();
    void syncHeadphoneDevice();
    void syncExternalMicDevice();
    void syncHDMIDevices(bool connected);

    // Graft onto macOS's IOAudioFamily, then create the audio devices
    IOTimerEventSource *familyTimer {nullptr};
    thread_call_t familyLoadCall {nullptr};
    uint32_t familyWaitTicks {0};
    uint32_t familyNextRequest {2};           // tick of the next load request (1 s ticks)
    volatile OSReturn familyLoadResult {0};   // result of the last load request
    bool startFamilyWait();
    // Intel graphics: the HDMI codec answers the controller reset only once the Intel graphics
    // driver has powered its audio, so the reset waits for the framebuffers (at most 30 s).
    uint32_t graphicsWaitStart {0};
    uint32_t framebufferTick {0};
    bool graphicsWaitDone {false};
    bool waitForIntelGraphics();
    // Radeon: one output per display needs the displays lit before the outputs are planned. The
    // start waits until the number of displays stops changing (at most 12 s).
    uint32_t radeonWaitStart {0};
    uint32_t radeonLit {0};
    uint32_t radeonChangeTick {0};
    bool radeonWaitDone {false};
    bool waitForRadeonDisplays();
    uint32_t radeonDisplayCount();
    static IOPCIDevice *findIntelGraphics();
    static bool hasDisplayWithAudio();
    int displayPowerState();
    static bool hasIntelGraphics();
    static bool hasIntelFramebuffer();
    bool startHardware();
    static void familyTimerFired(OSObject *owner, IOTimerEventSource *sender);
    static void requestFamilyLoad(thread_call_param_t owner, thread_call_param_t);
    int graftAppleFamily();
    bool createAudioDevices();
    void setupInput(int group = 0);
    void publishVolume(const char *key, uint32_t codec, uint32_t node, uint32_t caps);

    OSDictionary *probeCodec(uint32_t address);
    OSArray *probeWidgets(hda::Codec *codec);
    void readConnections(hda::Codec *codec, hda::Widget *widget, char *line, size_t size);

    const hda::Widget *findWidget(const hda::Codec *codec, uint32_t node) const {
        return hda::findWidget(codec, node);
    }
    void publishPath(const char *key, const hda::OutputPath &path);
};

#endif
