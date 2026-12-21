//
//  IOAudioHDAController.cpp
//  IOAudioHDA
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#include "IOAudioHDAController.hpp"
#include "IOAudioHDAEngine.hpp"
#include "HDARegisters.hpp"
#include "IOAudioPort.h"
#include "IOAudioStream.h"
#include "IOAudioControl.h"
#include "IOAudioEngineUserClient.h"
#include "IOAudioControlUserClient.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#define super IOAudioDevice
OSDefineMetaClassAndStructors(IOAudioHDAController, IOAudioDevice)

#define LOG(fmt, ...) IOLog("IOAudioHDA: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr uint32_t kMaxFunctionGroups = 8;
constexpr uint32_t kMaxFailedNodes    = 4;  // consecutive silent nodes before giving up on a codec

// AMD HDA-function PCI IDs for Radeon families with native macOS graphics
// support. These are the audio-function IDs, not the GPU-function IDs.
bool isNativeRadeonGPUAudio(uint16_t deviceID) {
    switch (deviceID) {
        case 0xAAE0: // Baffin / Polaris 11
        case 0xAAF0: // Ellesmere / Polaris 10 and 20
        case 0xAAF8: // Vega 10
        case 0xAB00: // Baffin / Polaris 11
        case 0xAB20: // Vega 20
        case 0xAB28: // Navi 21 and Navi 23
        case 0xAB38: // Navi 10
            return true;
        default:
            return false;
    }
}

const char *widgetTypeName(uint32_t type) {
    switch (type) {
        case hda::kWidgetAudioOut:   return "AudioOut";
        case hda::kWidgetAudioIn:    return "AudioIn";
        case hda::kWidgetMixer:      return "Mixer";
        case hda::kWidgetSelector:   return "Selector";
        case hda::kWidgetPin:        return "Pin";
        case hda::kWidgetPower:      return "Power";
        case hda::kWidgetVolumeKnob: return "VolumeKnob";
        case hda::kWidgetBeep:       return "Beep";
        case hda::kWidgetVendor:     return "Vendor";
        default:                     return "Reserved";
    }
}

const char *pinDeviceName(uint32_t config) {
    switch (hda::pinDevice(config)) {
        case 0x0: return "LineOut";
        case 0x1: return "Speaker";
        case 0x2: return "HPOut";
        case 0x3: return "CD";
        case 0x4: return "SPDIFOut";
        case 0x5: return "DigitalOut";
        case 0x6: return "ModemLine";
        case 0x7: return "ModemHandset";
        case 0x8: return "LineIn";
        case 0x9: return "AUX";
        case 0xA: return "MicIn";
        case 0xB: return "Telephony";
        case 0xC: return "SPDIFIn";
        case 0xD: return "DigitalIn";
        case 0xF: return "Other";
        default:  return "Reserved";
    }
}

const char *pinPortName(uint32_t config) {
    switch (hda::pinConnectivity(config)) {
        case 0x0: return "Jack";
        case 0x1: return "None";
        case 0x2: return "Fixed";
        default:  return "Both";
    }
}

void setNumber(OSDictionary *dict, const char *key, uint64_t value, unsigned bits) {
    OSNumber *number = OSNumber::withNumber(value, bits);
    if (number) {
        dict->setObject(key, number);
        number->release();
    }
}

void setString(OSDictionary *dict, const char *key, const char *value) {
    OSString *string = OSString::withCString(value);
    if (string) {
        dict->setObject(key, string);
        string->release();
    }
}

void setHex(OSDictionary *dict, const char *key, uint32_t value) {
    char text[16];
    snprintf(text, sizeof(text), "0x%08x", value);
    setString(dict, key, text);
}

} // namespace

// MARK: - Register access

uint8_t IOAudioHDAController::read8(uint32_t offset) const {
    return *reinterpret_cast<volatile uint8_t *>(registers + offset);
}

uint16_t IOAudioHDAController::read16(uint32_t offset) const {
    return OSReadLittleInt16(registers, offset);
}

uint32_t IOAudioHDAController::read32(uint32_t offset) const {
    return OSReadLittleInt32(registers, offset);
}

void IOAudioHDAController::write8(uint32_t offset, uint8_t value) {
    *reinterpret_cast<volatile uint8_t *>(registers + offset) = value;
}

void IOAudioHDAController::write16(uint32_t offset, uint16_t value) {
    OSWriteLittleInt16(registers, offset, value);
}

void IOAudioHDAController::write32(uint32_t offset, uint32_t value) {
    OSWriteLittleInt32(registers, offset, value);
}

// MARK: - IOService / IOAudioDevice

IOService *IOAudioHDAController::probe(IOService *provider, SInt32 *score) {
    char dummy[8];
    if (PE_parse_boot_argn("-iahdaoff", dummy, sizeof(dummy))) {
        LOG("disabled by -iahdaoff");
        return nullptr;
    }
    if (PE_parse_boot_argn("-x", dummy, sizeof(dummy))) {
        LOG("disabled in Safe Mode (-x)");
        return nullptr;
    }
    char rootDmg[16];
    if (PE_parse_boot_argn("root-dmg", rootDmg, sizeof(rootDmg))) {
        LOG("disabled in Recovery/Installer (root-dmg)");
        return nullptr;
    }
    IOPCIDevice *device = OSDynamicCast(IOPCIDevice, provider);
    if (device && device->configRead16(kIOPCIConfigVendorID) == 0x1002) {
        uint16_t deviceID = device->configRead16(kIOPCIConfigDeviceID);
        if (isNativeRadeonGPUAudio(deviceID)) {
            char filterNativeRadeon[8];
            if (PE_parse_boot_argn("-iahdaradoff", filterNativeRadeon, sizeof(filterNativeRadeon))) {
                LOG("native AMD GPU audio [%04x:%04x] left to macOS by -iahdaradoff", 0x1002, deviceID);
                return nullptr;
            }
            LOG("Radeon audio filter disabled; allowing IOAudioHDA for [%04x:%04x]", 0x1002, deviceID);
        }
        LOG("AMD GPU audio [%04x:%04x] not in native list; allowing IOAudioHDA", 0x1002, deviceID);
    }
    return super::probe(provider, score);
}

bool IOAudioHDAController::initHardware(IOService *provider) {
    if (!super::initHardware(provider)) return false;

    pciDevice = OSDynamicCast(IOPCIDevice, provider);
    if (!pciDevice) {
        LOG("provider is not a PCI device");
        return false;
    }
    pciDevice->retain();

    // Opt in to per-device AppleVTD IOMMU mapping before opening the PCI device.
    // Falls back cleanly to system mapper or direct DMA when VT-d is disabled.
    setProperty("IOPCIUseDeviceMapper", kOSBooleanTrue);
    pciOpened = pciDevice->open(this);
    dmaMapper = IOMapper::copyMapperForDevice(pciDevice);
    const char *mapperMode = "device";
    if (!dmaMapper) {
        IOMapper::checkForSystemMapper();
        dmaMapper = IOMapper::gSystem;
        if (dmaMapper) dmaMapper->retain();
        mapperMode = dmaMapper ? "system" : "direct";
    }
    setProperty("IOAudioHDADMAMapper", mapperMode);
    LOG("DMA mapper: %s (pciOpen=%d)", mapperMode, pciOpened ? 1 : 0);

    verbLock = IOLockAlloc();
    if (!verbLock) return false;

    setDeviceName("IOAudioHDA");
    setDeviceShortName("IOAudioHDA");
    setManufacturerName("chris1111");
    setDeviceTransportType(kIOAudioDeviceTransportTypeBuiltIn);

    // Nothing touches the controller yet. macOS's IOAudioFamily lives in the system kext
    // collection, which is only available once macOS has mounted its boot volume: by waiting
    // for it before starting the hardware, IOAudioHDA stays idle during the early boot of an
    // installer or a macOS update, exactly like a driver that is not there.
    if (!startFamilyWait()) {
        setState("family-wait-failed");
        return true;
    }
    setState("waiting-for-ioaudiofamily");
    return true;
}

// Names in the language given by iahda-lang=xx (boot-arg), else Info.plist IOAudioHDADefaultLanguage, else English.
void IOAudioHDAController::chooseLanguage() {
    char code[16] = "";
    words = nullptr;
    if (PE_parse_boot_argn("iahda-lang", code, sizeof(code)) && code[0]) {
        words = hda::findWords(code);
        if (!words) LOG("iahda-lang=%s: unknown language, names stay in English", code);
    } else if (OSString *plistLang = OSDynamicCast(OSString, getProperty("IOAudioHDADefaultLanguage"))) {
        const char *cstr = plistLang->getCStringNoCopy();
        if (cstr && cstr[0]) words = hda::findWords(cstr);
    }
    setProperty("IOAudioHDALanguage", lang().code);
    LOG("names in %s", lang().code);
}

bool IOAudioHDAController::startHardware() {
    IOService *provider = pciDevice;
    uint16_t vendor = pciDevice->configRead16(kIOPCIConfigVendorID);
    pciVendor = vendor;
    uint16_t device = pciDevice->configRead16(kIOPCIConfigDeviceID);
    LOG("starting on %s [%04x:%04x]", provider->getName(), vendor, device);

    // Bus mastering is enabled later, only when an audio engine is created.
    pciDevice->setMemoryEnable(true);

    registerMap = pciDevice->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    if (!registerMap) {
        LOG("cannot map BAR0");
        setState("bar-map-failed");
        return false;   // stays attached, the state is visible in ioreg
    }
    registers = reinterpret_cast<volatile uint8_t *>(registerMap->getVirtualAddress());

    uint16_t gcap = read16(hda::kRegGCAP);
    uint8_t vmaj = read8(hda::kRegVMAJ);
    uint8_t vmin = read8(hda::kRegVMIN);

    char info[128];
    snprintf(info, sizeof(info), "%04x:%04x GCAP=0x%04x HDA %u.%u OSS=%u ISS=%u BSS=%u",
             vendor, device, gcap, vmaj, vmin,
             (gcap >> 12) & 0xF, (gcap >> 8) & 0xF, (gcap >> 3) & 0x1F);
    setProperty("IOAudioHDAController", info);
    LOG("%s", info);

    uint16_t codecMask = 0;
    if (!resetController(&codecMask)) {
        setState("reset-failed");
        return false;
    }

    OSNumber *mask = OSNumber::withNumber(codecMask, 16);
    if (mask) {
        setProperty("IOAudioHDACodecMask", mask);
        mask->release();
    }

    if (!codecMask) {
        LOG("no codec reported after reset");
        setState("no-codec");
        return false;
    }

    OSArray *codecList = OSArray::withCapacity(4);
    if (!codecList) {
        setState("no-memory");
        return false;
    }

    for (uint32_t address = 0; address < 15; address++) {
        if (!(codecMask & (1u << address))) continue;
        OSDictionary *codec = probeCodec(address);
        if (codec) {
            codecList->setObject(codec);
            codec->release();
        }
    }

    setProperty("IOAudioHDACodecs", codecList);
    codecList->release();

    // Outputs: the main ones (speakers, headphones, line out) as before, then the other output
    // jacks of the same codec (more line outs, S/PDIF), each one with its own audio device.
    uint32_t outputStreams = (gcap >> 12) & 0xF;
    const hda::Codec *codecRefs[hda::kMaxCodecs] {};
    for (uint32_t i = 0; i < numCodecs && i < hda::kMaxCodecs; i++) codecRefs[i] = codecs[i];
    hda::OutputPlan *plan = IONewZero(hda::OutputPlan, 1);
    if (!plan) {
        setState("no-memory");
        return false;
    }
    chooseLanguage();
    hda::DigitalSink *sinks = IONewZero(hda::DigitalSink, hda::kMaxSinks);
    int numSinks = sinks ? detectDigitalSinks(sinks) : 0;
    hda::planOutputs(codecRefs, numCodecs, outputStreams, plan, lang(), sinks, numSinks);
    if (sinks) IODelete(sinks, hda::DigitalSink, hda::kMaxSinks);
    splitOutputs = plan->split;
    numMenuOutputs = plan->split ? plan->count : 0;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        outputPaths[i] = plan->path[i];
        outputPathValid[i] = plan->valid[i];
        outputKind[i] = plan->kind[i];
        strlcpy(outputNames[i], plan->name[i], sizeof(outputNames[i]));
        streamSlot[i] = plan->streamSlot[i];
        menuOrder[i] = plan->order[i];
        outputDP[i] = plan->displayPort[i];
    }
    bool headphonesOwnDAC = plan->headphonesOwnDAC;
    IODelete(plan, hda::OutputPlan, 1);
    if (numMirrorPins) setupMirrors(codecRefs);

    bool hasSpeaker = outputPathValid[hda::kOutputSpeaker];
    bool hasHeadphones = outputPathValid[hda::kOutputHeadphones];
    bool hasLineOut = outputPathValid[hda::kOutputLineOut];
    if (hasSpeaker)    publishPath("IOAudioHDASpeakerPath", outputPaths[hda::kOutputSpeaker]);
    if (hasHeadphones) publishPath("IOAudioHDAHeadphonePath", outputPaths[hda::kOutputHeadphones]);
    if (hasLineOut)    publishPath("IOAudioHDALineOutPath", outputPaths[hda::kOutputLineOut]);
    if (headphonesOwnDAC) LOG("headphones get their own DAC 0x%02x", outputPaths[hda::kOutputHeadphones].dac);

    // The other jacks, one line: "Line Out (Black): codec 0: DAC 0x03 -> 0x0d -> Pin 0x15; ..."
    char extra[768] = "";
    for (int i = hda::kFirstExtraOutput; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        const hda::OutputPath &p = outputPaths[i];
        char item[160];
        if (p.via) {
            snprintf(item, sizeof(item), "%s%s: codec %u: DAC 0x%02x -> 0x%02x -> Pin 0x%02x",
                     extra[0] ? "; " : "", outputNames[i], p.codec, p.dac, p.via, p.pin);
        } else {
            snprintf(item, sizeof(item), "%s%s: codec %u: DAC 0x%02x -> Pin 0x%02x",
                     extra[0] ? "; " : "", outputNames[i], p.codec, p.dac, p.pin);
        }
        strlcat(extra, item, sizeof(extra));
    }
    if (extra[0]) {
        setProperty("IOAudioHDAExtraOutputs", extra);
        LOG("IOAudioHDAExtraOutputs %s", extra);
    }

    // The manufacturer shown in System Information is the maker of the codec that plays.
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        const hda::Codec *codec = findCodec(outputPaths[i].codec);
        const char *maker = codec ? codecManufacturer(codec->vendorID) : nullptr;
        if (maker) setManufacturerName(maker);
        break;
    }

    uint32_t inputStreams = (gcap >> 8) & 0xF;
    uint32_t bidirStreams = (gcap >> 3) & 0x1F;
    numInputStreams = inputStreams;
    totalStreams = inputStreams + outputStreams + bidirStreams;
    if (totalStreams > kMaxStreams) totalStreams = kMaxStreams;

    bool hasHeadphoneJack = false;
    if (hasHeadphones) {
        const hda::Codec *hpCodec = findCodec(outputPaths[hda::kOutputHeadphones].codec);
        const hda::Widget *hpPin = hpCodec ? findWidget(hpCodec, outputPaths[hda::kOutputHeadphones].pin) : nullptr;
        hasHeadphoneJack = hpPin && (hpPin->pinCaps & hda::kPinCapsPresence) &&
                           hda::pinConnectivity(hpPin->config) == hda::kPinConnectivityJack;
    }
    char bootArgBuf[8];
    bool forceComboMic = PE_parse_boot_argn("iahda-combo-mic", bootArgBuf, sizeof(bootArgBuf)) ||
                         PE_parse_boot_argn("-iahda-combo-mic", bootArgBuf, sizeof(bootArgBuf));
    ctiaCoefEnabled = PE_parse_boot_argn("iahda-ctia", bootArgBuf, sizeof(bootArgBuf)) ||
                      PE_parse_boot_argn("-iahda-ctia", bootArgBuf, sizeof(bootArgBuf));
    lowLatency = PE_parse_boot_argn("-iahdalowlatency", bootArgBuf, sizeof(bootArgBuf)) != 0;

    hda::InputPlan *inPlan = IONewZero(hda::InputPlan, 1);
    if (inPlan) {
        hda::planInputs(codecRefs, numCodecs, inputStreams, hasHeadphoneJack, forceComboMic, inPlan);
        for (int g = 0; g < hda::kMaxInputs; g++) {
            inputPaths[g] = inPlan->path[g];
            inputPathValid[g] = inPlan->valid[g];
        }
        splitInputs = inPlan->split;
        micSwitch = inPlan->micSwitch;
        micJackPath = inPlan->switchJackPath;
        hotplugExternalMic = inPlan->externalHotplug;
        externalMicFollowsHeadphones = inPlan->externalFollowsHeadphones;
        dellComboQuirk = inPlan->dellComboQuirk;
        IODelete(inPlan, hda::InputPlan, 1);
    }

    if (inputPathValid[0]) {
        char text[128];
        if (inputPaths[0].via) {
            snprintf(text, sizeof(text), "codec %u: Pin 0x%02x -> 0x%02x -> ADC 0x%02x",
                     inputPaths[0].codec, inputPaths[0].pin, inputPaths[0].via, inputPaths[0].adc);
        } else {
            snprintf(text, sizeof(text), "codec %u: Pin 0x%02x -> ADC 0x%02x",
                     inputPaths[0].codec, inputPaths[0].pin, inputPaths[0].adc);
        }
        setProperty("IOAudioHDAMicPath", text);
        LOG("IOAudioHDAMicPath %s", text);
    }
    if (splitInputs && inputPathValid[1]) {
        char text[160];
        if (inputPaths[1].via) {
            snprintf(text, sizeof(text), "codec %u: Pin 0x%02x -> 0x%02x -> ADC 0x%02x%s",
                     inputPaths[1].codec, inputPaths[1].pin, inputPaths[1].via, inputPaths[1].adc,
                     dellComboQuirk ? " (combo-jack)" : "");
        } else {
            snprintf(text, sizeof(text), "codec %u: Pin 0x%02x -> ADC 0x%02x%s",
                     inputPaths[1].codec, inputPaths[1].pin, inputPaths[1].adc,
                     dellComboQuirk ? " (combo-jack)" : "");
        }
        setProperty("IOAudioHDAExternalMicPath", text);
        LOG("IOAudioHDAExternalMicPath %s", text);
    }

    bool anyOutput = false;
    for (int i = 0; i < hda::kMaxOutputs; i++) anyOutput |= outputPathValid[i];
    if (anyOutput && !hasSpeaker && !hasHeadphones && !hasLineOut) {
        const char *location = pciDevice->getLocation();
        snprintf(digitalTag, sizeof(digitalTag), "%04x-%s", device, location ? location : "0");
    }
    if (!anyOutput) {
        LOG("no output path, detection only");
        setState("detected-no-output");
        return false;
    }

    if (!outputStreams) {
        LOG("controller has no output stream");
        setState("no-output-stream");
        return false;
    }
    outputStream = hda::kRegSDBase + inputStreams * hda::kSDSize;

    if (hasSpeaker || hasHeadphones || hasLineOut) {
        setDeviceTransportType(kIOAudioDeviceTransportTypeBuiltIn);
    } else {
        setDeviceTransportType(kIOAudioDeviceTransportTypePCI);
    }

    if (vendor == 0x8086) applyIntelSettings();
    pciDevice->setBusMasterEnable(true);
    setupPositionBuffer();
    setupInterrupts();

    // Configure the codec once: power, routing, pins and EAPD stay on from now on.
    chooseSampleFormats();
    saveCodecBootState();
    setupOutputs();

    // Which output jacks can report a plug, then enable one output only (speakers first).
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        const hda::Codec *codec = findCodec(outputPaths[i].codec);
        const hda::Widget *pin = codec ? findWidget(codec, outputPaths[i].pin) : nullptr;
        outputPresence[i] = pin && (pin->pinCaps & hda::kPinCapsPresence) &&
                            hda::pinConnectivity(pin->config) == hda::kPinConnectivityJack;
    }
    if (splitOutputs) applySplitRoute();
    else              applyOutputRoute(autoOutput());
    publishCodecDiag("IOAudioHDABootRegs");

    return true;   // ready: the audio devices can be created
}

bool IOAudioHDAController::createAudioDevices() {
    if (splitOutputs) {
        // One engine per output, created in menu order: line out, the other jacks, internal
        // speakers, headphones. When the headphone jack reports plugs, the Headphones device is
        // only added while headphones are plugged in (see syncHeadphoneDevice).
        hotplugHeadphones = outputPathValid[1] && outputPresence[1] && numMenuOutputs >= 2;
        hotplugHDMI = outputPathValid[0] && numMenuOutputs >= 2;
        for (int k = 0; k < numMenuOutputs; k++) {
            int i = menuOrder[k];
            if (!outputPathValid[i]) continue;
            if (i == 1 && hotplugHeadphones) continue;
            if (hotplugHDMI && outputKind[i] == hda::kKindHDMI) continue;
            IOAudioHDAEngine *outputEngine = new IOAudioHDAEngine;
            if (!outputEngine || !outputEngine->initWithController(this, false, i) ||
                activateAudioEngine(outputEngine) != kIOReturnSuccess) {
                LOG("cannot create the %s engine", outputName(i));
                OSSafeReleaseNULL(outputEngine);
                continue;
            }
            groupEngine[i] = outputEngine;
            if (!engine) {
                engine = outputEngine;
                engine->retain();
            }
        }
        if (!engine) {
            setState("engine-init-failed");
            return true;
        }
    } else {
        engine = new IOAudioHDAEngine;
        if (!engine || !engine->initWithController(this, false, 0)) {
            LOG("cannot create the output engine");
            OSSafeReleaseNULL(engine);
            setState("engine-init-failed");
            return true;
        }
        if (activateAudioEngine(engine) != kIOReturnSuccess) {
            LOG("cannot activate the output engine");
            OSSafeReleaseNULL(engine);
            setState("engine-activate-failed");
            return true;
        }
    }

    // Input: first input stream descriptor; a failure here keeps the output working.
    // Input streams come first, so the output streams start after at least one input stream.
    if (inputPathValid[0] && numInputStreams > 0) {
        inputStream = hda::kRegSDBase;
        setupInput(0);
        if (micSwitch) setupMicJack();

        inputEngines[0] = new IOAudioHDAEngine;
        if (!inputEngines[0] || !inputEngines[0]->initWithController(this, true, 0) ||
            activateAudioEngine(inputEngines[0]) != kIOReturnSuccess) {
            LOG("cannot create the primary input engine, output only");
            OSSafeReleaseNULL(inputEngines[0]);
        }

        if (splitInputs && inputPathValid[1] && numInputStreams >= 2) {
            setupInput(1);
            if (!hotplugExternalMic) {
                inputEngines[1] = new IOAudioHDAEngine;
                if (!inputEngines[1] || !inputEngines[1]->initWithController(this, true, 1) ||
                    activateAudioEngine(inputEngines[1]) != kIOReturnSuccess) {
                    LOG("cannot create the external microphone engine");
                    OSSafeReleaseNULL(inputEngines[1]);
                } else {
                    setProperty("IOAudioHDAExternalMicDevice", true);
                }
            }
        }
    }

    disableUnusedPins();
    startJackDetection();
    startDisplayWatch();

    bool anyInput = inputEngines[0] != nullptr || inputEngines[1] != nullptr;
    setState(anyInput ? "engine-active-in-out" : "engine-active");
    LOG("audio engines active (%s)", anyInput ? "output + input" : "output");
    return true;
}

void IOAudioHDAController::stop(IOService *provider) {
    LOG("stopping");
    if (familyTimer) {
        familyTimer->cancelTimeout();
        if (getWorkLoop()) getWorkLoop()->removeEventSource(familyTimer);
    }
    if (jackTimer) {
        jackTimer->cancelTimeout();
        if (getWorkLoop()) getWorkLoop()->removeEventSource(jackTimer);
    }
    if (displayTimer) {
        displayTimer->cancelTimeout();
        if (getWorkLoop()) getWorkLoop()->removeEventSource(displayTimer);
    }
    if (interruptSource) {
        interruptSource->disable();
        if (registers) write32(hda::kRegINTCTL, 0);
        if (getWorkLoop()) getWorkLoop()->removeEventSource(interruptSource);
    }
    disablePositionBuffer();
    super::stop(provider);
}

void IOAudioHDAController::free() {
    OSSafeReleaseNULL(engine);
    for (int g = 0; g < hda::kMaxInputs; g++) OSSafeReleaseNULL(inputEngines[g]);
    for (int i = 0; i < hda::kMaxOutputs; i++) OSSafeReleaseNULL(groupEngine[i]);
    OSSafeReleaseNULL(interruptSource);
    OSSafeReleaseNULL(jackTimer);
    OSSafeReleaseNULL(displayTimer);
    OSSafeReleaseNULL(familyTimer);
    releasePositionBuffer();
    if (familyLoadCall) {
        if (thread_call_cancel(familyLoadCall)) release();   // drop the reference of a pending request
        thread_call_free(familyLoadCall);
        familyLoadCall = nullptr;
    }
    for (uint32_t i = 0; i < hda::kMaxCodecs; i++) {
        if (codecs[i]) {
            IOFree(codecs[i], sizeof(hda::Codec));
            codecs[i] = nullptr;
        }
    }
    if (verbLock) {
        IOLockFree(verbLock);
        verbLock = nullptr;
    }
    registers = nullptr;
    OSSafeReleaseNULL(registerMap);
    OSSafeReleaseNULL(dmaMapper);
    if (pciOpened && pciDevice) {
        pciDevice->close(this);
        pciOpened = false;
    }
    OSSafeReleaseNULL(pciDevice);
    super::free();
}

void IOAudioHDAController::setState(const char *state) {
    setProperty("IOAudioHDAState", state);
}

// MARK: - Controller

bool IOAudioHDAController::resetController(uint16_t *codecMask) {
    bool restoreCgctl = false;
    uint8_t savedCgctl = 0;
    if (pciVendor == 0x8086 && pciDevice) {
        savedCgctl = pciDevice->configRead8(hda::kPCIIntelCGCTL);
        if (savedCgctl & hda::kCGCTLMISCBDCGE) {
            pciDevice->configWrite8(hda::kPCIIntelCGCTL, static_cast<uint8_t>(savedCgctl & ~hda::kCGCTLMISCBDCGE));
            restoreCgctl = true;
        }
    }

    // Firmware may leave the CORB/RIRB engines running. The Immediate
    // Command interface only works while they are stopped.
    write8(hda::kRegCORBCTL, read8(hda::kRegCORBCTL) & ~hda::kCORBCTLRun);
    write8(hda::kRegRIRBCTL, read8(hda::kRegRIRBCTL) & ~hda::kRIRBCTLDMARun);
    write32(hda::kRegINTCTL, 0);
    write32(hda::kRegDPLBASE, 0);
    write32(hda::kRegDPUBASE, 0);

    // Clear stale codec status bits (write 1 to clear).
    write16(hda::kRegSTATESTS, hda::kSTATESTSMask);

    // Enter reset.
    write32(hda::kRegGCTL, read32(hda::kRegGCTL) & ~hda::kGCTLReset);
    uint32_t wait = 0;
    while (read32(hda::kRegGCTL) & hda::kGCTLReset) {
        if (++wait > 1000) {
            LOG("controller did not enter reset");
            if (restoreCgctl) pciDevice->configWrite8(hda::kPCIIntelCGCTL, savedCgctl);
            return false;
        }
        IODelay(100);
    }
    IODelay(100); // keep CRST low at least 100 us

    // Leave reset.
    write32(hda::kRegGCTL, read32(hda::kRegGCTL) | hda::kGCTLReset);
    wait = 0;
    while (!(read32(hda::kRegGCTL) & hda::kGCTLReset)) {
        if (++wait > 1000) {
            LOG("controller did not leave reset");
            if (restoreCgctl) pciDevice->configWrite8(hda::kPCIIntelCGCTL, savedCgctl);
            return false;
        }
        IODelay(100);
    }

    // Codecs request a status change within 521 us after reset.
    uint16_t mask = 0;
    for (int attempt = 0; attempt < 20 && !mask; attempt++) {
        IOSleep(1);
        mask = read16(hda::kRegSTATESTS) & hda::kSTATESTSMask;
    }

    if (restoreCgctl) pciDevice->configWrite8(hda::kPCIIntelCGCTL, savedCgctl);

    LOG("reset done, STATESTS=0x%04x", mask);
    *codecMask = mask;
    return true;
}

bool IOAudioHDAController::sendCommand(uint32_t command, uint32_t *response) {
    if (!registers || !verbLock) return false;

    bool ok = false;
    IOLockLock(verbLock);

    uint32_t wait = 0;
    while (read16(hda::kRegICIS) & hda::kICISBusy) {
        if (++wait > 1000) break;
        IODelay(10);
    }

    // Recover if a previous unresponsive codec (e.g. unpowered HDMI) left ICISBusy stuck.
    if (wait > 1000) {
        write16(hda::kRegICIS, 0);
        IODelay(20);
        write16(hda::kRegICIS, hda::kICISValid);
        IODelay(10);
        wait = 0;
    }

    if (wait <= 1000) {
        write16(hda::kRegICIS, hda::kICISValid); // clear previous response
        write32(hda::kRegICOI, command);
        write16(hda::kRegICIS, hda::kICISBusy);  // send

        for (wait = 0; wait < 1000; wait++) {
            if (read16(hda::kRegICIS) & hda::kICISValid) {
                uint32_t value = read32(hda::kRegICII);
                if (response) *response = value;
                ok = true;
                break;
            }
            IODelay(10);
        }
        if (!ok) {
            write16(hda::kRegICIS, 0);
            IODelay(10);
        }
    }

    IOLockUnlock(verbLock);

    if (!ok) LOG("no response to command 0x%08x", command);
    return ok;
}

bool IOAudioHDAController::sendVerb(uint32_t codec, uint32_t node, uint32_t verb,
                                    uint32_t payload, uint32_t *response) {
    uint32_t command = ((codec & 0xF) << 28) | ((node & 0x7F) << 20) |
                       ((verb & 0xFFF) << 8) | (payload & 0xFF);
    return sendCommand(command, response);
}

bool IOAudioHDAController::sendVerb16(uint32_t codec, uint32_t node, uint32_t verb, uint32_t payload) {
    uint32_t command = ((codec & 0xF) << 28) | ((node & 0x7F) << 20) |
                       ((verb & 0xF) << 16) | (payload & 0xFFFF);
    return sendCommand(command, nullptr);
}

bool IOAudioHDAController::getParameter(uint32_t codec, uint32_t node,
                                        uint32_t parameter, uint32_t *value) {
    return sendVerb(codec, node, hda::kVerbGetParameter, parameter, value);
}

// MARK: - Codec enumeration

OSDictionary *IOAudioHDAController::probeCodec(uint32_t address) {
    uint32_t vendorID = 0, revisionID = 0, nodeCount = 0;
    if (!getParameter(address, 0, hda::kParamVendorID, &vendorID)) return nullptr;
    getParameter(address, 0, hda::kParamRevisionID, &revisionID);
    enableIntelHDMICodec(address, vendorID);
    getParameter(address, 0, hda::kParamNodeCount, &nodeCount);

    OSDictionary *dict = OSDictionary::withCapacity(8);
    if (!dict) return nullptr;

    setNumber(dict, "Address", address, 8);
    setHex(dict, "VendorID", vendorID);
    setHex(dict, "RevisionID", revisionID);
    LOG("codec #%u vendor 0x%08x revision 0x%08x", address, vendorID, revisionID);

    uint32_t first = (nodeCount >> 16) & 0xFF;
    uint32_t count = nodeCount & 0xFF;
    if (count > kMaxFunctionGroups) count = kMaxFunctionGroups;

    OSArray *groups = OSArray::withCapacity(count ? count : 1);
    if (!groups) return dict;

    for (uint32_t fg = first; fg < first + count; fg++) {
        uint32_t type = 0, subsystem = 0;
        if (!getParameter(address, fg, hda::kParamFunctionGroup, &type)) continue;
        sendVerb(address, fg, hda::kVerbGetSubsystemID, 0, &subsystem);
        type &= 0xFF;

        OSDictionary *group = OSDictionary::withCapacity(4);
        if (!group) continue;
        setNumber(group, "Node", fg, 8);
        setHex(group, "SubsystemID", subsystem);
        setString(group, "Type", type == hda::kFunctionGroupAudio ? "Audio" :
                                 type == hda::kFunctionGroupModem ? "Modem" : "Other");
        LOG("  function group 0x%02x type 0x%02x subsystem 0x%08x", fg, type, subsystem);

        if (type == hda::kFunctionGroupAudio && numCodecs < hda::kMaxCodecs) {
            hda::Codec *codec = static_cast<hda::Codec *>(IOMallocZero(sizeof(hda::Codec)));
            if (codec) {
                codec->address = static_cast<uint8_t>(address);
                codec->audioGroup = static_cast<uint8_t>(fg);
                codec->vendorID = vendorID;
                codec->subsystemID = subsystem;
                uint32_t afgPCM = 0;
                if (getParameter(address, fg, hda::kParamPCMSupport, &afgPCM)) {
                    codec->pcmCaps = afgPCM;
                }
                codecs[numCodecs++] = codec;

                OSArray *widgets = probeWidgets(codec);
                if (widgets) {
                    group->setObject("Widgets", widgets);
                    widgets->release();
                }
            }
        }

        groups->setObject(group);
        group->release();
    }

    dict->setObject("FunctionGroups", groups);
    groups->release();
    return dict;
}

OSArray *IOAudioHDAController::probeWidgets(hda::Codec *codec) {
    uint32_t nodeCount = 0;
    if (!getParameter(codec->address, codec->audioGroup, hda::kParamNodeCount, &nodeCount)) return nullptr;

    uint32_t first = (nodeCount >> 16) & 0xFF;
    uint32_t count = nodeCount & 0xFF;
    if (count > hda::kMaxWidgets) count = hda::kMaxWidgets;
    codec->firstNode = static_cast<uint8_t>(first);

    OSArray *widgets = OSArray::withCapacity(count ? count : 1);
    if (!widgets) return nullptr;

    uint32_t failedNodes = 0;
    for (uint32_t node = first; node < first + count; node++) {
        uint32_t caps = 0;
        if (!getParameter(codec->address, node, hda::kParamWidgetCaps, &caps)) {
            if (++failedNodes >= kMaxFailedNodes) {
                LOG("codec #%u stopped responding, widget scan aborted at node 0x%02x", codec->address, node);
                break;
            }
            continue;
        }
        failedNodes = 0;

        hda::Widget *widget = &codec->widgets[codec->numWidgets++];
        widget->node = static_cast<uint8_t>(node);
        widget->caps = caps;
        widget->type = static_cast<uint8_t>(hda::widgetType(caps));

        char line[256];
        snprintf(line, sizeof(line), "0x%02x %s caps=0x%08x", node, widgetTypeName(widget->type), caps);

        if (widget->type == hda::kWidgetPin) {
            sendVerb(codec->address, node, hda::kVerbGetConfigDefault, 0, &widget->config);
            getParameter(codec->address, node, hda::kParamPinCaps, &widget->pinCaps);
            char pin[96];
            snprintf(pin, sizeof(pin), " pincaps=0x%08x cfg=0x%08x [%s %s]",
                     widget->pinCaps, widget->config, pinPortName(widget->config), pinDeviceName(widget->config));
            strlcat(line, pin, sizeof(line));
        } else if (widget->type == hda::kWidgetAudioOut || widget->type == hda::kWidgetAudioIn) {
            uint32_t pcm = 0;
            if ((caps & hda::kWidgetCapsFormatOverride) && getParameter(codec->address, node, hda::kParamPCMSupport, &pcm) && pcm) {
                widget->pcmCaps = pcm;
            } else {
                widget->pcmCaps = codec->pcmCaps;
            }
        }

        if (caps & hda::kWidgetCapsConnList) {
            readConnections(codec, widget, line, sizeof(line));
        }

        LOG("    %s", line);
        OSString *entry = OSString::withCString(line);
        if (entry) {
            widgets->setObject(entry);
            entry->release();
        }
    }

    fixIntelDisplayConnections(codec, widgets);
    return widgets;
}

void IOAudioHDAController::readConnections(hda::Codec *codec, hda::Widget *widget,
                                           char *line, size_t size) {
    uint32_t lengthInfo = 0;
    if (!getParameter(codec->address, widget->node, hda::kParamConnListLength, &lengthInfo)) return;

    bool longForm = lengthInfo & 0x80;
    uint32_t length = lengthInfo & 0x7F;
    if (!length) return;

    uint32_t perResponse = longForm ? 2 : 4;
    uint32_t entryBits = longForm ? 16 : 8;
    uint32_t rangeFlag = longForm ? 0x8000 : 0x80;
    uint32_t nodeMask = longForm ? 0x7FFF : 0x7F;

    strlcat(line, " conn=", size);
    uint32_t previous = 0;
    char item[16];

    auto add = [&](uint32_t node) {
        if (widget->numConnections >= hda::kMaxConnections) return;
        snprintf(item, sizeof(item), "%s0x%02x", widget->numConnections ? "," : "", node);
        strlcat(line, item, size);
        widget->connections[widget->numConnections++] = static_cast<uint8_t>(node);
    };

    for (uint32_t index = 0; index < length && widget->numConnections < hda::kMaxConnections; index += perResponse) {
        uint32_t response = 0;
        if (!sendVerb(codec->address, widget->node, hda::kVerbGetConnListEntry, index, &response)) return;

        for (uint32_t slot = 0; slot < perResponse && index + slot < length; slot++) {
            uint32_t entry = (response >> (slot * entryBits)) & ((1u << entryBits) - 1);
            uint32_t target = entry & nodeMask;

            if ((entry & rangeFlag) && previous && target > previous) {
                for (uint32_t n = previous + 1; n <= target; n++) add(n);  // range entry
            } else {
                add(target);
            }
            previous = target;
        }
    }
}

// MARK: - Output path

void IOAudioHDAController::publishPath(const char *key, const hda::OutputPath &path) {
    char text[96];
    if (path.via) {
        snprintf(text, sizeof(text), "codec %u: DAC 0x%02x -> 0x%02x -> Pin 0x%02x",
                 path.codec, path.dac, path.via, path.pin);
    } else {
        snprintf(text, sizeof(text), "codec %u: DAC 0x%02x -> Pin 0x%02x", path.codec, path.dac, path.pin);
    }
    setProperty(key, text);
    LOG("%s %s", key, text);
}

// MARK: - Playback setup

void IOAudioHDAController::applyIntelSettings() {
    // Same settings Linux applies to Intel HDA controllers: traffic class TC0,
    // and snooped DMA so the controller sees what the CPU writes to the buffer.
    uint8_t tcsel = pciDevice->configRead8(hda::kPCITCSEL);
    if (tcsel & 0x07) pciDevice->configWrite8(hda::kPCITCSEL, tcsel & ~0x07);

    uint16_t devc = pciDevice->configRead16(hda::kPCIIntelDEVC);
    if (devc & hda::kDEVCNoSnoop) pciDevice->configWrite16(hda::kPCIIntelDEVC, devc & ~hda::kDEVCNoSnoop);

    LOG("Intel settings: TCSEL 0x%02x -> 0x%02x, DEVC 0x%04x -> 0x%04x", tcsel, tcsel & ~0x07,
        devc, devc & ~hda::kDEVCNoSnoop);
}

const char *IOAudioHDAController::codecManufacturer(uint32_t vendorID) {
    switch (vendorID >> 16) {
        case 0x10ec: return "Realtek Semiconductor Co., Ltd.";
        case 0x14f1: return "Conexant Systems, Inc.";
        case 0x111d: return "IDT, Inc.";
        case 0x8384: return "SigmaTel, Inc.";
        case 0x1106: return "VIA Technologies, Inc.";
        case 0x11d4: return "Analog Devices, Inc.";
        case 0x1013: return "Cirrus Logic, Inc.";
        case 0x434d: return "C-Media Electronics Inc.";
        case 0x1002:
        case 0x1022: return "Advanced Micro Devices, Inc.";
        case 0x8086: return "Intel Corporation";
        case 0x10de: return "NVIDIA Corporation";
        default:     return nullptr;   // unknown maker: the name stays chris1111
    }
}

const hda::Codec *IOAudioHDAController::findCodec(uint32_t address) const {
    for (uint32_t i = 0; i < numCodecs; i++) {
        if (codecs[i]->address == address) return codecs[i];
    }
    return nullptr;
}

uint32_t IOAudioHDAController::ampOffset(const hda::Codec *codec, const hda::Widget *widget, bool output) {
    // Amp capabilities come from the widget when it overrides them, else from the audio group.
    uint32_t node = (widget->caps & hda::kWidgetCapsAmpOverride) ? widget->node : codec->audioGroup;
    uint32_t caps = 0;
    getParameter(codec->address, node, output ? hda::kParamAmpOutCaps : hda::kParamAmpInCaps, &caps);
    return caps & 0x7F;  // step that gives 0 dB
}

void IOAudioHDAController::setPowerD0(const hda::Codec *codec, const hda::Widget *widget) {
    if (widget && (widget->caps & hda::kWidgetCapsPowerCtrl)) {
        sendVerb(codec->address, widget->node, hda::kVerbSetPowerState, 0, nullptr);
    }
}

void IOAudioHDAController::unmuteOutputAmp(const hda::Codec *codec, const hda::Widget *widget) {
    if (widget && (widget->caps & hda::kWidgetCapsOutAmp)) {
        uint32_t gain = ampOffset(codec, widget, true);
        sendVerb16(codec->address, widget->node, hda::kVerbSetAmpGainMute,
                   hda::kAmpOutput | hda::kAmpLeft | hda::kAmpRight | gain);
    }
}

void IOAudioHDAController::configurePath(const hda::OutputPath &path, uint16_t format, bool headphones, bool digital) {
    const hda::Codec *codec = findCodec(path.codec);
    if (!codec) return;
    const hda::Widget *dac = findWidget(codec, path.dac);
    const hda::Widget *via = path.via ? findWidget(codec, path.via) : nullptr;
    const hda::Widget *pin = findWidget(codec, path.pin);
    if (!dac || !pin) return;

    setPowerD0(codec, dac);
    setPowerD0(codec, via);
    setPowerD0(codec, pin);

    // Converter format; the stream tag is attached only while the engine runs.
    sendVerb16(codec->address, dac->node, hda::kVerbSetConverterFormat, format);
    sendVerb(codec->address, dac->node, hda::kVerbSetStreamChannel, 0, nullptr);
    if (digital) {
        // S/PDIF: the digital converter sends nothing until its digital output is enabled.
        sendVerb(codec->address, dac->node, hda::kVerbSetDigiConvert1, hda::kDigiConvertEnable, nullptr);
    }
    unmuteOutputAmp(codec, dac);

    if (via) {
        if (via->type == hda::kWidgetSelector) {
            sendVerb(codec->address, via->node, hda::kVerbSetConnectSelect, path.viaConnection, nullptr);
        } else if (via->caps & hda::kWidgetCapsInAmp) {
            // Open only the DAC input of the mixer. Every other input (on Realtek codecs the
            // analog loopback mixer that collects the mic and line-in jacks) is muted, so jack
            // noise cannot reach the output whatever state the firmware left it in.
            uint32_t gain = ampOffset(codec, via, false);
            uint32_t inputs = via->numConnections ? via->numConnections : 1u;
            if (inputs > 16) inputs = 16;   // the amp index field is 4 bits
            for (uint32_t index = 0; index < inputs; index++) {
                bool used = index == path.viaConnection;
                for (int other = 0; other < hda::kMaxOutputs && !used; other++) {   // another output on the same mixer
                    used = outputPathValid[other] && outputPaths[other].codec == path.codec &&
                           outputPaths[other].via == path.via && outputPaths[other].viaConnection == index;
                }
                sendVerb16(codec->address, via->node, hda::kVerbSetAmpGainMute,
                           hda::kAmpInput | hda::kAmpLeft | hda::kAmpRight | (index << 8) |
                           (used ? gain : 0x80u));   // bit 7 = mute
            }
        }
        unmuteOutputAmp(codec, via);
    }

    if (pin->numConnections > 1) {
        sendVerb(codec->address, pin->node, hda::kVerbSetConnectSelect, path.pinConnection, nullptr);
    }
    unmuteOutputAmp(codec, pin);
    sendVerb(codec->address, pin->node, hda::kVerbSetPinControl,
             hda::kPinControlOut | (headphones ? hda::kPinControlHP : 0), nullptr);
    if (pin->pinCaps & hda::kPinCapsEAPD) {
        sendVerb(codec->address, pin->node, hda::kVerbSetEAPD, hda::kEAPDEnable, nullptr);
    }

    LOG("path ready: codec %u DAC 0x%02x -> Pin 0x%02x%s", path.codec, path.dac, path.pin,
        headphones ? " (headphones)" : digital ? " (digital)" : "");
}

void IOAudioHDAController::addVolumeNode(const hda::OutputPath &path, int group) {
    const hda::Codec *codec = findCodec(path.codec);
    if (!codec) return;

    // The first widget with an output amp, from the DAC towards the pin.
    const uint8_t candidates[3] = { path.dac, path.via, path.pin };
    for (uint8_t node : candidates) {
        const hda::Widget *widget = node ? findWidget(codec, node) : nullptr;
        if (!widget || !(widget->caps & hda::kWidgetCapsOutAmp)) continue;

        for (uint32_t i = 0; i < numVolumeNodes[group]; i++) {
            if (volumeNodes[group][i].codec == path.codec && volumeNodes[group][i].node == node) return;  // already listed
        }
        if (numVolumeNodes[group] >= 3) return;

        uint32_t ampNode = (widget->caps & hda::kWidgetCapsAmpOverride) ? widget->node : codec->audioGroup;
        uint32_t caps = 0;
        if (!getParameter(codec->address, ampNode, hda::kParamAmpOutCaps, &caps)) return;
        uint32_t steps = (caps >> 8) & 0x7F;
        if (!steps) return;   // fixed-gain amp, nothing to control

        if (!numVolumeNodes[group]) {
            volumeSteps[group]    = steps;
            volumeStepSize[group] = (caps >> 16) & 0x7F;
            volumeOffset[group]   = caps & 0x7F;
            volumeMuteCapable[group] = (caps & hda::kAmpCapsMute) != 0;
        } else if (!(caps & hda::kAmpCapsMute)) {
            volumeMuteCapable[group] = false;   // the device mutes through all its amps, so all must be able to
        }
        volumeNodes[group][numVolumeNodes[group]++] = { path.codec, node, false, 0 };
        if (numVolumeNodes[group] == 1) {
            char key[48];
            if (group >= hda::kFirstExtraOutput) {
                snprintf(key, sizeof(key), "IOAudioHDAOutput%dVolume", group);
            } else {
                strlcpy(key, group == 1 ? "IOAudioHDAHeadphoneVolume" : group == 2 ? "IOAudioHDALineOutVolume"
                                                                                   : "IOAudioHDAOutputVolume",
                        sizeof(key));
            }
            publishVolume(key, path.codec, node, caps);
        }
        return;
    }
}

// MARK: - Sample format

// 24-bit samples when the converter itself says it carries them (its own PCM sizes, or those of
// its function group), and only on analog converters: HDMI, DisplayPort and S/PDIF stay 16-bit,
// which every display accepts. Anything unclear is 16-bit, the format that always worked.
uint16_t IOAudioHDAController::converterFormat(const hda::Codec *codec, const hda::Widget *converter, bool digital) {
    if (digital || !codec || !converter) return hda::kFormat48k16Stereo;
    uint32_t node = (converter->caps & hda::kWidgetCapsFormatOverride) ? converter->node : codec->audioGroup;
    uint32_t sizes = 0;
    if (!node || !getParameter(codec->address, node, hda::kParamPCMSupport, &sizes)) return hda::kFormat48k16Stereo;
    return (sizes & hda::kPCMSupport24Bit) ? hda::kFormat48k24Stereo : hda::kFormat48k16Stereo;
}

// Decided once, before the codec is set up: the stream descriptors and the converters of an
// engine must carry the same format, so every later question gets this answer again.
void IOAudioHDAController::chooseSampleFormats() {
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        outputFormat[i] = hda::kFormat48k16Stereo;
        if (!outputPathValid[i]) continue;
        const hda::Codec *codec = findCodec(outputPaths[i].codec);
        const hda::Widget *dac = codec ? findWidget(codec, outputPaths[i].dac) : nullptr;
        bool digital = outputKind[i] == hda::kKindDigital || outputKind[i] == hda::kKindHDMI;
        outputFormat[i] = converterFormat(codec, dac, digital);
    }
    // A converter shared by several outputs (speakers and line out on one DAC) has one format.
    for (int a = 0; a < hda::kMaxOutputs; a++) {
        for (int b = a + 1; b < hda::kMaxOutputs; b++) {
            if (!outputPathValid[a] || !outputPathValid[b] || !sameDAC(a, b)) continue;
            if (outputFormat[a] != outputFormat[b]) outputFormat[a] = outputFormat[b] = hda::kFormat48k16Stereo;
        }
    }
    for (int g = 0; g < hda::kMaxInputs; g++) {
        inputFormat[g] = hda::kFormat48k16Stereo;
        if (!inputPathValid[g]) continue;
        const hda::Codec *codec = findCodec(inputPaths[g].codec);
        const hda::Widget *adc = codec ? findWidget(codec, inputPaths[g].adc) : nullptr;
        inputFormat[g] = converterFormat(codec, adc, false);
    }
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (outputPathValid[i]) {
            LOG("output %d (codec %u, DAC 0x%02x): %d-bit samples", i, outputPaths[i].codec, outputPaths[i].dac,
                outputFormat[i] == hda::kFormat48k24Stereo ? 24 : 16);
        }
    }
    for (int g = 0; g < hda::kMaxInputs; g++) {
        if (inputPathValid[g]) {
            LOG("input[%d] (codec %u, ADC 0x%02x): %d-bit samples", g, inputPaths[g].codec, inputPaths[g].adc,
                inputFormat[g] == hda::kFormat48k24Stereo ? 24 : 16);
        }
    }
}

uint16_t IOAudioHDAController::streamFormatFor(bool input, int group) const {
    if (input) {
        if (group < 0 || group >= hda::kMaxInputs) return hda::kFormat48k16Stereo;
        return inputFormat[group] ? inputFormat[group] : hda::kFormat48k16Stereo;
    }
    bool any = false;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i] || groupOf(i) != group) continue;
        any = true;
        if (outputFormat[i] != hda::kFormat48k24Stereo) return outputFormat[i] ? outputFormat[i] : hda::kFormat48k16Stereo;
    }
    return any ? hda::kFormat48k24Stereo : hda::kFormat48k16Stereo;
}

uint32_t IOAudioHDAController::getPCMCaps(bool input, int group) const {
    uint32_t caps = 0;
    if (input) {
        if (group >= 0 && group < hda::kMaxInputs && inputPathValid[group]) {
            const hda::Codec *codec = findCodec(inputPaths[group].codec);
            const hda::Widget *adc = codec ? findWidget(codec, inputPaths[group].adc) : nullptr;
            if (adc && adc->pcmCaps) caps = adc->pcmCaps;
            else if (codec && codec->pcmCaps) caps = codec->pcmCaps;
        }
        return caps ? caps : hda::kPCMDefault48k16;
    }
    if (splitOutputs) {
        if (group >= 0 && group < hda::kMaxOutputs && outputPathValid[group]) {
            const hda::Codec *codec = findCodec(outputPaths[group].codec);
            const hda::Widget *dac = codec ? findWidget(codec, outputPaths[group].dac) : nullptr;
            if (dac && dac->pcmCaps) caps = dac->pcmCaps;
            else if (codec && codec->pcmCaps) caps = codec->pcmCaps;
            // Keep digital HDMI/DP/SPDIF outputs at 48k/16-bit safe unless explicitly analog.
            if (outputKind[group] == hda::kKindDigital || outputKind[group] == hda::kKindHDMI) {
                caps = (caps & ~hda::kPCMBit24) | hda::kPCMBit16;
            }
        }
        return caps ? caps : hda::kPCMDefault48k16;
    }
    bool first = true;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        const hda::Codec *codec = findCodec(outputPaths[i].codec);
        const hda::Widget *dac = codec ? findWidget(codec, outputPaths[i].dac) : nullptr;
        uint32_t c = (dac && dac->pcmCaps) ? dac->pcmCaps : (codec ? codec->pcmCaps : 0);
        if (!c) continue;
        caps = first ? c : (caps & c);
        first = false;
    }
    return caps ? caps : hda::kPCMDefault48k16;
}

bool IOAudioHDAController::supports24Bit(bool input, int group) const {
    uint32_t caps = getPCMCaps(input, group);
    if (!(caps & hda::kPCMBit24)) return false;
    if (!input && splitOutputs && group >= 0 && group < hda::kMaxOutputs) {
        if (outputKind[group] == hda::kKindDigital || outputKind[group] == hda::kKindHDMI) return false;
    }
    return true;
}

void IOAudioHDAController::resetStreamPositionTracking(uint32_t sdIndex) {
    if (sdIndex < kMaxStreams) dpibSeenNonZero[sdIndex] = false;
}

void IOAudioHDAController::setConverterFormat(bool input, int group, uint16_t format) {
    if (!format) return;
    if (input) {
        if (group < 0 || group >= hda::kMaxInputs) return;
        inputFormat[group] = format;
        if (inputPathValid[group]) sendVerb16(inputPaths[group].codec, inputPaths[group].adc, hda::kVerbSetConverterFormat, format);
        return;
    }
    if (group < 0 || group >= hda::kMaxOutputs) return;
    outputFormat[group] = format;
    if (splitOutputs) {
        if (!outputPathValid[group]) return;
        sendVerb16(outputPaths[group].codec, outputPaths[group].dac, hda::kVerbSetConverterFormat, format);
        if (group == mirrorGroup) {
            for (int k = 0; k < numMirrors; k++) {
                sendVerb16(mirrorPaths[k].codec, mirrorPaths[k].dac, hda::kVerbSetConverterFormat, format);
            }
        }
        return;
    }
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i] || groupOf(i) != group) continue;
        outputFormat[i] = format;
        sendVerb16(outputPaths[i].codec, outputPaths[i].dac, hda::kVerbSetConverterFormat, format);
    }
}

void IOAudioHDAController::setupOutputs() {
    for (int i = 0; i < hda::kMaxOutputs; i++) outputPinState[i] = -1;
    // On Skylake..Comet Lake (Gen9) during DarkWake, graphics Power Well 2 is off
    // so the Intel HDMI codec will not answer verbs; skip HDMI verbs until display wakes.
    bool hdmiPowerOff = (displayPowerState() == 0);
    // Audio function group of each codec used to D0 once, then give it time to settle.
    uint32_t powered = 0;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        if (hdmiPowerOff && outputKind[i] == hda::kKindHDMI) continue;
        const hda::Codec *codec = findCodec(outputPaths[i].codec);
        if (!codec || (powered & (1u << codec->address))) continue;
        sendVerb(codec->address, codec->audioGroup, hda::kVerbSetPowerState, 0, nullptr);
        powered |= 1u << codec->address;
    }
    if (powered) IOSleep(50);
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        if (hdmiPowerOff && outputKind[i] == hda::kKindHDMI) continue;
        bool digital = outputKind[i] == hda::kKindDigital || outputKind[i] == hda::kKindHDMI;
        uint16_t format = streamFormatFor(false, groupOf(i));
        configurePath(outputPaths[i], format, i == hda::kOutputHeadphones, digital);
        if (i == mirrorGroup) {
            for (int k = 0; k < numMirrors; k++) configurePath(mirrorPaths[k], format, false, true);
        }
        if (outputKind[i] == hda::kKindHDMI) setupHDMI(i);
        addVolumeNode(outputPaths[i], groupOf(i));
    }
}

void IOAudioHDAController::publishVolume(const char *key, uint32_t codec, uint32_t node, uint32_t caps) {
    char text[128];
    snprintf(text, sizeof(text), "codec %u node 0x%02x amp caps 0x%08x: %u steps, step size %u, 0 dB at %u",
             codec, node, caps, (caps >> 8) & 0x7F, (caps >> 16) & 0x7F, caps & 0x7F);
    setProperty(key, text);
    LOG("%s %s", key, text);
}

bool IOAudioHDAController::getVolumeRange(bool input, int group, uint32_t *numSteps, uint32_t *stepSize, uint32_t *offset) const {
    if (input) {
        if (group < 0 || group >= hda::kMaxInputs || !hasInputVolume[group]) return false;
        *numSteps = inputSteps[group];
        *stepSize = inputStepSize[group];
        *offset   = inputOffset[group];
        return true;
    }
    if (group < 0 || group >= hda::kMaxOutputs || !numVolumeNodes[group]) return false;
    *numSteps = volumeSteps[group];
    *stepSize = volumeStepSize[group];
    *offset   = volumeOffset[group];
    return true;
}

void IOAudioHDAController::setVolume(bool input, int group, uint32_t gain, bool mute) {
    if (input) {
        if (group < 0 || group >= hda::kMaxInputs || !hasInputVolume[group]) return;
        if (gain > inputSteps[group]) gain = inputSteps[group];
        const VolumeNode &v = inputVolumeNode[group];
        uint32_t payload = (v.inputAmp ? hda::kAmpInput : hda::kAmpOutput) | hda::kAmpLeft | hda::kAmpRight |
                           (static_cast<uint32_t>(v.index) << 8) | (mute ? 0x80 : 0) | gain;
        sendVerb16(v.codec, v.node, hda::kVerbSetAmpGainMute, payload);
        return;
    }
    setOutputLevels(group, gain, gain, mute, mute);
}

// Output amps, each channel on its own (balance).
void IOAudioHDAController::setOutputLevels(int group, uint32_t left, uint32_t right, bool muteLeft, bool muteRight) {
    if (group < 0 || group >= hda::kMaxOutputs) return;
    // A device sharing its DAC with the device playing right now: its level is applied when it starts.
    if (splitOutputs && dacUser[group] >= 0 && dacUser[group] != group) return;
    if (left > volumeSteps[group]) left = volumeSteps[group];
    if (right > volumeSteps[group]) right = volumeSteps[group];
    uint32_t payloadLeft = hda::kAmpOutput | hda::kAmpLeft | (muteLeft ? 0x80 : 0) | left;
    uint32_t payloadRight = hda::kAmpOutput | hda::kAmpRight | (muteRight ? 0x80 : 0) | right;
    bool same = left == right && muteLeft == muteRight;
    for (uint32_t i = 0; i < numVolumeNodes[group]; i++) {
        const VolumeNode &v = volumeNodes[group][i];
        if (same) {
            sendVerb16(v.codec, v.node, hda::kVerbSetAmpGainMute, payloadLeft | hda::kAmpRight);
        } else {
            sendVerb16(v.codec, v.node, hda::kVerbSetAmpGainMute, payloadLeft);
            sendVerb16(v.codec, v.node, hda::kVerbSetAmpGainMute, payloadRight);
        }
    }
}

const char *IOAudioHDAController::outputName(int group) const {
    if (!splitOutputs) return "IOAudioHDA Output";
    if (group < 0 || group >= hda::kMaxOutputs || !outputNames[group][0]) return "IOAudioHDA Output";
    return outputNames[group];
}

// The output device's name, shown by Audio MIDI Setup and System Information, and by Sound
// settings when the device has no data source selector (a single output).
// One device per output: that output's name. One device for everything: the only output's
// name, or the generic word when it switches between several (Sound settings then show the
// data source names).
const char *IOAudioHDAController::outputDeviceName(int group) const {
    if (splitOutputs) return outputName(group);
    int only = -1, count = 0;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        if (only < 0) only = i;
        count++;
    }
    if (count == 1 && outputNames[only][0]) return outputNames[only];
    if (count > 1) return lang().output;
    return "IOAudioHDA Output";
}

// The input device's name, shown by Audio MIDI Setup and System Information (Sound settings
// show the data source instead). One input: named after its pin, like its data source.
// Built-in and jack microphones on one device: the generic word, true for both.
const char *IOAudioHDAController::inputName(int group) const {
    if (splitInputs) return (group == hda::kInputExternal) ? lang().externalMic : lang().internalMic;
    if (micSwitch) return lang().microphone;
    if (!inputPathValid[0]) return "IOAudioHDA Input";
    const char *name = nullptr;
    inputSourceValue(&name);
    return name ? name : "IOAudioHDA Input";
}

bool IOAudioHDAController::dacShared(int index) const {
    for (int h = 0; h < hda::kMaxOutputs; h++) {
        if (h != index && outputPathValid[h] && sameDAC(h, index)) return true;
    }
    return false;
}

void IOAudioHDAController::startConverters(bool input, int group, uint8_t streamTag) {
    uint32_t payload = static_cast<uint32_t>(streamTag) << 4;
    if (input) {
        if (group >= 0 && group < hda::kMaxInputs && inputPathValid[group]) {
            sendVerb16(inputPaths[group].codec, inputPaths[group].adc, hda::kVerbSetConverterFormat, inputFormat[group]);
            sendVerb(inputPaths[group].codec, inputPaths[group].adc, hda::kVerbSetStreamChannel, payload, nullptr);
        }
        return;
    }
    if (splitOutputs) {
        // This device takes its DAC (possibly shared): attach it to our stream, then only its pin plays.
        if (!outputPathValid[group]) return;
        if (outputKind[group] == hda::kKindHDMI) prepareHDMIStream(group);
        sendVerb16(outputPaths[group].codec, outputPaths[group].dac, hda::kVerbSetConverterFormat, outputFormat[group]);
        sendVerb(outputPaths[group].codec, outputPaths[group].dac, hda::kVerbSetStreamChannel, payload, nullptr);
        if (group == mirrorGroup) {   // the other HDMI pins take the same stream
            for (int k = 0; k < numMirrors; k++) {
                sendVerb16(mirrorPaths[k].codec, mirrorPaths[k].dac, hda::kVerbSetConverterFormat, outputFormat[group]);
                sendVerb(mirrorPaths[k].codec, mirrorPaths[k].dac, hda::kVerbSetStreamChannel, payload, nullptr);
            }
        }
        for (int h = 0; h < hda::kMaxOutputs; h++) {
            if (outputPathValid[h] && sameDAC(h, group)) dacUser[h] = group;
        }
        applySplitRoute();
        return;
    }
    uint32_t done[hda::kMaxOutputs] = {};
    uint32_t count = 0;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i] || groupOf(i) != group) continue;
        uint32_t key = (static_cast<uint32_t>(outputPaths[i].codec) << 8) | outputPaths[i].dac;
        bool seen = false;
        for (uint32_t j = 0; j < count; j++) seen |= (done[j] == key);
        if (seen) continue;
        done[count++] = key;
        sendVerb16(outputPaths[i].codec, outputPaths[i].dac, hda::kVerbSetConverterFormat, outputFormat[group]);
        sendVerb(outputPaths[i].codec, outputPaths[i].dac, hda::kVerbSetStreamChannel, payload, nullptr);
    }
}

void IOAudioHDAController::stopConverters(bool input, int group) {
    // Only detach the converters from the stream; pins and amps stay on (no pops).
    if (input) {
        if (group >= 0 && group < hda::kMaxInputs && inputPathValid[group]) {
            sendVerb(inputPaths[group].codec, inputPaths[group].adc, hda::kVerbSetStreamChannel, 0, nullptr);
        }
        return;
    }
    if (splitOutputs) {
        // Release the DAC only if this device still owns it (another one may have taken it).
        if (!outputPathValid[group] || dacUser[group] != group) return;
        sendVerb(outputPaths[group].codec, outputPaths[group].dac, hda::kVerbSetStreamChannel, 0, nullptr);
        if (group == mirrorGroup) {
            for (int k = 0; k < numMirrors; k++) {
                sendVerb(mirrorPaths[k].codec, mirrorPaths[k].dac, hda::kVerbSetStreamChannel, 0, nullptr);
            }
        }
        for (int h = 0; h < hda::kMaxOutputs; h++) {
            if (outputPathValid[h] && sameDAC(h, group)) dacUser[h] = -1;
        }
        return;
    }
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i] || groupOf(i) != group) continue;
        sendVerb(outputPaths[i].codec, outputPaths[i].dac, hda::kVerbSetStreamChannel, 0, nullptr);
    }
}

// MARK: - Input path

bool IOAudioHDAController::isDigitalMic(const hda::Widget *pin) const {
    return pin && pin->type == hda::kWidgetPin &&
           hda::pinDevice(pin->config) == hda::kPinDeviceMicIn &&
           hda::pinConnectivity(pin->config) != hda::kPinConnectivityJack &&
           hda::pinConnectionType(pin->config) == hda::kPinConnectionDigital;
}

uint32_t IOAudioHDAController::boostStep(uint32_t caps, uint32_t maxQuarterDb) {
    // Highest step whose gain above 0 dB stays within maxQuarterDb (1/4 dB units).
    uint32_t offset = caps & 0x7F, steps = (caps >> 8) & 0x7F, quarterDb = ((caps >> 16) & 0x7F) + 1;
    uint32_t best = offset;
    for (uint32_t step = offset; step <= steps; step++) {
        if ((step - offset) * quarterDb <= maxQuarterDb) best = step;
    }
    return best;
}

void IOAudioHDAController::setupInput(int group) {
    if (group < 0 || group >= hda::kMaxInputs || !inputPathValid[group]) return;
    const hda::InputPath &path = inputPaths[group];
    uint16_t format = streamFormatFor(true, group);
    const hda::Codec *codec = findCodec(path.codec);
    if (!codec) return;
    const hda::Widget *adc = findWidget(codec, path.adc);
    const hda::Widget *via = path.via ? findWidget(codec, path.via) : nullptr;
    const hda::Widget *pin = findWidget(codec, path.pin);
    if (!adc || !pin) return;

    setPowerD0(codec, adc);
    setPowerD0(codec, via);
    setPowerD0(codec, pin);

    sendVerb16(codec->address, adc->node, hda::kVerbSetConverterFormat, format);
    sendVerb(codec->address, adc->node, hda::kVerbSetStreamChannel, 0, nullptr);
    if (adc->numConnections > 1) {
        sendVerb(codec->address, adc->node, hda::kVerbSetConnectSelect, path.adcConnection, nullptr);
    }

    if (via) {
        if (via->type == hda::kWidgetSelector) {
            sendVerb(codec->address, via->node, hda::kVerbSetConnectSelect, path.viaConnection, nullptr);
        } else if (via->caps & hda::kWidgetCapsInAmp) {
            uint32_t gain = ampOffset(codec, via, false);
            uint32_t inputs = via->numConnections > 16 ? 16 : via->numConnections;
            for (uint32_t v = 0; v < inputs; v++) {
                bool needed = (v == path.viaConnection);
                if (!needed && splitInputs) {
                    for (int other = 0; other < hda::kMaxInputs; other++) {
                        if (other != group && inputPathValid[other] &&
                            inputPaths[other].codec == path.codec &&
                            inputPaths[other].via == path.via &&
                            inputPaths[other].viaConnection == v) {
                            needed = true;
                            break;
                        }
                    }
                }
                uint32_t val = needed ? gain : 0x80u;
                sendVerb16(codec->address, via->node, hda::kVerbSetAmpGainMute,
                           hda::kAmpInput | hda::kAmpLeft | hda::kAmpRight | (v << 8) | val);
            }
        }
    }

    uint32_t control = hda::kPinControlIn;
    if (pin->pinCaps & hda::kPinCapsVRef80) control |= hda::kPinControlVRef80;
    sendVerb(codec->address, pin->node, hda::kVerbSetPinControl, control, nullptr);

    struct Candidate { const hda::Widget *widget; bool inputAmp; uint8_t index; };
    const Candidate candidates[3] = {
        { via, false, 0 },
        { adc, true, path.adcConnection },
        { pin, true, 0 },
    };
    for (const Candidate &candidate : candidates) {
        const hda::Widget *w = candidate.widget;
        if (!w) continue;
        uint32_t ampBit = candidate.inputAmp ? hda::kWidgetCapsInAmp : hda::kWidgetCapsOutAmp;
        if (!(w->caps & ampBit)) continue;

        uint32_t ampNode = (w->caps & hda::kWidgetCapsAmpOverride) ? w->node : codec->audioGroup;
        uint32_t caps = 0;
        getParameter(codec->address, ampNode, candidate.inputAmp ? hda::kParamAmpInCaps : hda::kParamAmpOutCaps, &caps);
        uint32_t offset = caps & 0x7F;
        uint32_t steps = (caps >> 8) & 0x7F;

        if (!hasInputVolume[group] && steps) {
            hasInputVolume[group] = true;
            inputVolumeNode[group] = { codec->address, w->node, candidate.inputAmp, candidate.index };
            inputSteps[group] = steps;
            inputStepSize[group] = (caps >> 16) & 0x7F;
            inputOffset[group] = offset;
            publishVolume(group == hda::kInputExternal ? "IOAudioHDAExternalMicVolume" : "IOAudioHDAInputVolume",
                          codec->address, w->node, caps);
        }
        uint32_t gainStep = offset;
        bool isVolumeAmp = hasInputVolume[group] &&
                           inputVolumeNode[group].node == w->node &&
                           inputVolumeNode[group].inputAmp == candidate.inputAmp;
        if (w == pin && candidate.inputAmp && !isVolumeAmp && steps > offset) {
            if (isDigitalMic(pin)) {
                gainStep = boostStep(caps, 30 * 4);
                uint32_t quarterDb = ((caps >> 16) & 0x7F) + 1;
                char text[96];
                snprintf(text, sizeof(text), "codec %u Pin 0x%02x: +%u dB (step %u of %u)", codec->address, w->node,
                         (gainStep - offset) * quarterDb / 4, gainStep, steps);
                setProperty("IOAudioHDAMicBoost", text);
                LOG("IOAudioHDAMicBoost %s", text);
            } else if (group == hda::kInputExternal) {
                gainStep = boostStep(caps, 20 * 4);
                uint32_t quarterDb = ((caps >> 16) & 0x7F) + 1;
                char text[96];
                snprintf(text, sizeof(text), "codec %u Pin 0x%02x: +%u dB (step %u of %u)", codec->address, w->node,
                         (gainStep - offset) * quarterDb / 4, gainStep, steps);
                setProperty("IOAudioHDAExternalMicBoost", text);
                LOG("IOAudioHDAExternalMicBoost %s", text);
            }
        }
        sendVerb16(codec->address, w->node, hda::kVerbSetAmpGainMute,
                   (candidate.inputAmp ? hda::kAmpInput : hda::kAmpOutput) | hda::kAmpLeft | hda::kAmpRight |
                   (static_cast<uint32_t>(candidate.index) << 8) | gainStep);
    }

    LOG("input[%d] ready: codec %u Pin 0x%02x -> ADC 0x%02x", group, path.codec, path.pin, path.adc);
}

// MARK: - Jack detection

void IOAudioHDAController::setupMicJack() {
    if (!micSwitch || !inputPathValid[0]) return;
    const hda::Codec *codec = findCodec(micJackPath.codec);
    if (!codec) return;
    const hda::Widget *adc = findWidget(codec, micJackPath.adc);
    const hda::Widget *pin = findWidget(codec, micJackPath.pin);
    if (!adc || !pin) return;
    bool adcSwitch = !micJackPath.via && adc->numConnections > 1;

    setPowerD0(codec, pin);
    uint32_t control = hda::kPinControlIn;
    if (pin->pinCaps & hda::kPinCapsVRef80) control |= hda::kPinControlVRef80;
    sendVerb(codec->address, pin->node, hda::kVerbSetPinControl, control, nullptr);
    if (pin->caps & hda::kWidgetCapsInAmp) {
        sendVerb16(codec->address, pin->node, hda::kVerbSetAmpGainMute,
                   hda::kAmpInput | hda::kAmpLeft | hda::kAmpRight | ampOffset(codec, pin, false));
    }
    if (adcSwitch && (adc->caps & hda::kWidgetCapsInAmp)) {
        sendVerb16(codec->address, adc->node, hda::kVerbSetAmpGainMute,
                   hda::kAmpInput | hda::kAmpLeft | hda::kAmpRight |
                   (static_cast<uint32_t>(micJackPath.adcConnection) << 8) | ampOffset(codec, adc, false));
    }

    char text[96];
    if (micJackPath.via) {
        snprintf(text, sizeof(text), "codec %u: Pin 0x%02x -> 0x%02x -> ADC 0x%02x",
                 micJackPath.codec, micJackPath.pin, micJackPath.via, micJackPath.adc);
    } else {
        snprintf(text, sizeof(text), "codec %u: Pin 0x%02x -> ADC 0x%02x",
                 micJackPath.codec, micJackPath.pin, micJackPath.adc);
    }
    setProperty("IOAudioHDAMicJackPath", text);
    LOG("IOAudioHDAMicJackPath %s", text);
}

void IOAudioHDAController::applyRealtekHeadsetCoef(uint32_t codecAddress, bool enable) {
    const hda::Codec *codec = findCodec(codecAddress);
    if (!codec || (codec->vendorID >> 16) != 0x10ec || !findWidget(codec, 0x20)) return;
    sendVerb16(codecAddress, 0x20, hda::kVerbSetCoefIndex, 0x0045);
    uint32_t cur = 0;
    if (!sendVerb(codecAddress, 0x20, hda::kVerbGetProcCoef, 0, &cur)) return;
    uint32_t mask = 0xF800u;
    uint32_t val  = enable ? 0xD000u : 0xC000u;
    uint16_t next = static_cast<uint16_t>((cur & ~mask) | (val & mask));
    sendVerb16(codecAddress, 0x20, hda::kVerbSetCoefIndex, 0x0045);
    sendVerb16(codecAddress, 0x20, hda::kVerbSetProcCoef, next);
    LOG("Realtek COEF 0x45 updated: 0x%04x -> 0x%04x (CTIA=%d)", static_cast<unsigned>(cur & 0xFFFF), next, enable ? 1 : 0);
}

void IOAudioHDAController::saveCodecBootState() {
    if (!outputPathValid[0]) return;
    const hda::Codec *codec = findCodec(outputPaths[0].codec);
    if (!codec || (codec->vendorID >> 16) != 0x10ec) return;
    savedBootCodec = codec->address;

    // Power AFG to D0 so GPIO and vendor COEF reads reflect the live BIOS state.
    sendVerb(codec->address, codec->audioGroup, hda::kVerbSetPowerState, 0, nullptr);
    IOSleep(10);

    uint32_t gpioCaps = 0;
    if (getParameter(codec->address, codec->audioGroup, hda::kParamGPIOCount, &gpioCaps) && (gpioCaps & 0xFFu) > 0) {
        uint32_t mask = 0, dir = 0, data = 0;
        if (sendVerb(codec->address, codec->audioGroup, hda::kVerbGetGPIOMask, 0, &mask) &&
            sendVerb(codec->address, codec->audioGroup, hda::kVerbGetGPIODir,  0, &dir) &&
            sendVerb(codec->address, codec->audioGroup, hda::kVerbGetGPIOData, 0, &data)) {
            savedGPIOMask = static_cast<uint8_t>(mask & 0xFFu);
            savedGPIODir  = static_cast<uint8_t>(dir & 0xFFu);
            savedGPIOData = static_cast<uint8_t>(data & 0xFFu);
            hasSavedBootGPIO = true;
            char text[96];
            snprintf(text, sizeof(text), "count=%u mask=0x%02x dir=0x%02x data=0x%02x",
                     static_cast<unsigned>(gpioCaps & 0xFFu), savedGPIOMask, savedGPIODir, savedGPIOData);
            setProperty("IOAudioHDABootGPIO", text);
            LOG("saved Realtek boot GPIO: %s", text);
        }
    }

    if (findWidget(codec, 0x20)) {
        uint32_t savedCount = 0;
        for (uint16_t idx = 0; idx < 128; idx++) {
            sendVerb16(codec->address, 0x20, hda::kVerbSetCoefIndex, idx);
            uint32_t val = 0;
            if (sendVerb(codec->address, 0x20, hda::kVerbGetProcCoef, 0, &val)) {
                savedBootCoefs[idx] = static_cast<uint16_t>(val & 0xFFFFu);
                savedCount++;
            }
        }
        hasSavedBootCoefs = (savedCount == 128);
        LOG("saved %u Realtek boot COEFs (node 0x20)", savedCount);
    }
}

void IOAudioHDAController::restoreCodecBootState() {
    const hda::Codec *codec = findCodec(savedBootCodec);
    if (!codec || (codec->vendorID >> 16) != 0x10ec) return;

    uint32_t gpioRestored = 0;
    if (hasSavedBootGPIO && (savedGPIOMask || savedGPIODir || savedGPIOData)) {
        sendVerb(codec->address, codec->audioGroup, hda::kVerbSetGPIOMask, savedGPIOMask, nullptr);
        sendVerb(codec->address, codec->audioGroup, hda::kVerbSetGPIODir,  savedGPIODir,  nullptr);
        sendVerb(codec->address, codec->audioGroup, hda::kVerbSetGPIOData, savedGPIOData, nullptr);
        gpioRestored = 1;
    }

    // Re-assert EAPD on all analog pins that advertise it (Dell ALC295 uses both Pin 0x14 and Pin 0x21).
    for (int i = 0; i < 2; i++) {
        if (!outputPathValid[i]) continue;
        const hda::Widget *pin = findWidget(codec, outputPaths[i].pin);
        if (pin && (pin->pinCaps & hda::kPinCapsEAPD)) {
            sendVerb(codec->address, pin->node, hda::kVerbSetEAPD, hda::kEAPDEnable, nullptr);
        }
    }

    char summary[128];
    snprintf(summary, sizeof(summary), "gpio=%u eapd=1", gpioRestored);
    setProperty("IOAudioHDAWakeRestored", summary);
    LOG("wake: restored Realtek boot state (%s)", summary);
}

void IOAudioHDAController::publishCodecDiag(const char *key) {
    if (!registers || !pciDevice || !outputPathValid[0]) return;
    uint16_t cmd  = pciDevice->configRead16(0x04);
    uint8_t tcsel = pciDevice->configRead8(hda::kPCITCSEL);
    uint8_t cgctl = pciDevice->configRead8(hda::kPCIIntelCGCTL);
    uint16_t devc = pciDevice->configRead16(hda::kPCIIntelDEVC);
    uint32_t gctl = read32(hda::kRegGCTL);
    uint16_t icis = read16(hda::kRegICIS);
    uint32_t sd   = streamBase(false, 0);
    uint32_t sdctl = read32(sd + hda::kSDCTL0);
    uint32_t lpib  = read32(sd + hda::kSDLPIB);

    const hda::OutputPath &spk = outputPaths[0];
    const hda::Codec *codec = findCodec(spk.codec);
    uint32_t afgPwr = 0, dacPwr = 0, dacAmp = 0, dacStr = 0, dacFmt = 0;
    uint32_t pinPwr = 0, pinCtl = 0, pinEapd = 0, pinAmp = 0;
    if (codec) {
        sendVerb(spk.codec, codec->audioGroup, hda::kVerbGetPowerState, 0, &afgPwr);
        sendVerb(spk.codec, spk.dac, hda::kVerbGetPowerState, 0, &dacPwr);
        sendVerb(spk.codec, spk.dac, 0xBA0, 0, &dacAmp);
        sendVerb(spk.codec, spk.dac, 0xF06, 0, &dacStr);
        sendVerb(spk.codec, spk.dac, 0xA00, 0, &dacFmt);
        sendVerb(spk.codec, spk.pin, hda::kVerbGetPowerState, 0, &pinPwr);
        sendVerb(spk.codec, spk.pin, 0xF07, 0, &pinCtl);
        sendVerb(spk.codec, spk.pin, 0xF0C, 0, &pinEapd);
        sendVerb(spk.codec, spk.pin, 0xBA0, 0, &pinAmp);
    }
    char buf[256];
    snprintf(buf, sizeof(buf),
             "pci=%04x tc=%02x cg=%02x devc=%04x gctl=%02x icis=%02x sd=%06x lpib=%u | afg=%02x dac(p=%02x a=%02x s=%02x f=%04x) pin14(p=%02x c=%02x e=%02x a=%02x)",
             cmd, tcsel, cgctl, devc, gctl & 0xFF, icis & 0xFF, sdctl & 0xFFFFFF, lpib,
             afgPwr & 0xFF, dacPwr & 0xFF, dacAmp & 0xFF, dacStr & 0xFF, dacFmt & 0xFFFF,
             pinPwr & 0xFF, pinCtl & 0xFF, pinEapd & 0xFF, pinAmp & 0xFF);
    setProperty(key, buf);
    LOG("%s: %s", key, buf);
}

// MARK: - Jack presence and routing

bool IOAudioHDAController::readPresence(uint32_t codecAddress, uint32_t node, bool trigger) {
    // Pins that ask for it get one Execute Pin Sense, at start and after wake only. On some
    // Realtek codecs (ALC897) it runs an impedance measurement that clicks in the outputs,
    // so it is never sent from the 250 ms jack timer: the presence bit updates by itself.
    const hda::Codec *codec = findCodec(codecAddress);
    const hda::Widget *pin = codec ? findWidget(codec, node) : nullptr;
    if (trigger && pin && (pin->pinCaps & hda::kPinCapsTrigger)) {
        sendVerb(codecAddress, node, hda::kVerbExecutePinSense, 0, nullptr);
    }
    uint32_t sense = 0;
    if (!sendVerb(codecAddress, node, hda::kVerbGetPinSense, 0, &sense)) return false;
    return (sense & hda::kPinSensePresence) != 0;
}

SInt32 IOAudioHDAController::outputSourceValue(int index) const {
    if (index < 0 || index >= hda::kMaxOutputs) return kIOAudioSelectorControlSelectionValueNone;
    switch (outputKind[index]) {
        case hda::kKindSpeaker:    return kIOAudioSelectorControlSelectionValueInternalSpeaker;
        case hda::kKindHeadphones: return kIOAudioSelectorControlSelectionValueHeadphones;
        case hda::kKindDigital:    return kIOAudioSelectorControlSelectionValueSPDIF;
        case hda::kKindHDMI:       return static_cast<SInt32>(0x68646D69);   // 'hdmi'
        default:                   return kIOAudioSelectorControlSelectionValueLine;
    }
}

int IOAudioHDAController::autoOutput() const {
    // Headphones, then a plugged line out, then the built-in speakers, then whatever exists.
    if (outputPathValid[1] && outputPresence[1] && outputPlugged[1]) return 1;
    if (outputPathValid[2] && outputPresence[2] && outputPlugged[2]) return 2;
    if (outputPathValid[0]) return 0;
    if (outputPathValid[2]) return 2;
    if (outputPathValid[1]) return 1;
    return -1;
}

void IOAudioHDAController::setOutputPin(int index, bool on) {
    if (index < 0 || index >= hda::kMaxOutputs) return;
    int8_t desired = on ? 1 : 0;
    if (outputPinState[index] == desired) return;
    outputPinState[index] = desired;

    const hda::OutputPath &path = outputPaths[index];
    const hda::Codec *codec = findCodec(path.codec);
    const hda::Widget *pin = codec ? findWidget(codec, path.pin) : nullptr;
    const int grp = groupOf(index);
    const bool pinIsVolume = (grp >= 0 && grp < hda::kMaxOutputs && numVolumeNodes[grp] > 0 &&
                              volumeNodes[grp][0].codec == path.codec && volumeNodes[grp][0].node == path.pin);
    const bool hasPinMute = pin && (pin->caps & hda::kWidgetCapsOutAmp) && !pinIsVolume;
    const bool hasSpeakerEAPD = (index == 0) && pin && (pin->pinCaps & hda::kPinCapsEAPD);
    uint32_t control = on ? (hda::kPinControlOut | (index == 1 ? hda::kPinControlHP : 0)) : 0;

    if (!on) {
        if (hasPinMute) {
            sendVerb16(path.codec, path.pin, hda::kVerbSetAmpGainMute,
                       hda::kAmpOutput | hda::kAmpLeft | hda::kAmpRight | 0x80u);
            IOSleep(2);
        }
        if (hasSpeakerEAPD) sendVerb(path.codec, path.pin, hda::kVerbSetEAPD, 0, nullptr);
        sendVerb(path.codec, path.pin, hda::kVerbSetPinControl, 0, nullptr);
    } else {
        if (hasSpeakerEAPD) {
            sendVerb(path.codec, path.pin, hda::kVerbSetEAPD, hda::kEAPDEnable, nullptr);
            IOSleep(5);
        }
        sendVerb(path.codec, path.pin, hda::kVerbSetPinControl, control, nullptr);
        if (hasPinMute) unmuteOutputAmp(codec, pin);
    }
}

void IOAudioHDAController::disableUnusedPins() {
    // Pins on no path are turned off (no output, no input, no microphone bias voltage), so
    // an open jack or a powered bias line cannot add noise. Jack sensing keeps working.
    char list[160] = "";
    for (uint32_t c = 0; c < numCodecs; c++) {
        const hda::Codec *codec = codecs[c];
        if (!codec) continue;
        bool usedCodec = false;
        for (int g = 0; g < hda::kMaxInputs; g++) {
            if (inputPathValid[g] && inputPaths[g].codec == codec->address) usedCodec = true;
        }
        for (int i = 0; i < hda::kMaxOutputs; i++) {
            if (outputPathValid[i] && outputPaths[i].codec == codec->address) usedCodec = true;
        }
        if (!usedCodec) continue;   // codecs we do not drive (HDMI) are left alone

        for (uint32_t w = 0; w < codec->numWidgets; w++) {
            const hda::Widget &pin = codec->widgets[w];
            if (pin.type != hda::kWidgetPin) continue;
            bool used = false;
            for (int i = 0; i < hda::kMaxOutputs && !used; i++) {
                used = outputPathValid[i] && outputPaths[i].codec == codec->address && outputPaths[i].pin == pin.node;
            }
            for (int g = 0; g < hda::kMaxInputs && !used; g++) {
                used = inputPathValid[g] && inputPaths[g].codec == codec->address && inputPaths[g].pin == pin.node;
            }
            for (int k = 0; k < numMirrors && !used; k++) {
                used = mirrorPaths[k].codec == codec->address && mirrorPaths[k].pin == pin.node;
            }
            if (micSwitch && micJackPath.codec == codec->address && micJackPath.pin == pin.node) used = true;
            if (used) continue;

            sendVerb(codec->address, pin.node, hda::kVerbSetPinControl, 0, nullptr);
            char item[8];
            snprintf(item, sizeof(item), "%s0x%02x", list[0] ? " " : "", pin.node);
            strlcat(list, item, sizeof(list));
        }
    }
    setProperty("IOAudioHDAUnusedPinsOff", list[0] ? list : "none");
    LOG("unused pins off: %s", list[0] ? list : "none");
}

void IOAudioHDAController::applyOutputRoute(int index) {
    if (index < 0 || index > 2 || !outputPathValid[index]) return;
    // Only the selected output plays; the other output pins are turned off.
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (outputPathValid[i]) setOutputPin(i, i == index);
    }
    activeOutput = index;
    static const char *const names[3] = { "internal speakers", "headphones", "line out" };
    LOG("output route: %s (Pin 0x%02x)", names[index], outputPaths[index].pin);
    setProperty("IOAudioHDAActiveOutput", names[index]);
}

void IOAudioHDAController::applySplitRoute() {
    // One device per output. A pin plays when its device owns the DAC (or the DAC is its own);
    // the internal speakers stay quiet while headphones are plugged in.
    bool headphonesIn = outputPathValid[1] && outputPresence[1] && outputPlugged[1];
    char active[512] = "";
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i]) continue;
        bool on = dacShared(i) ? (dacUser[i] == i) : true;
        if (i == 0 && headphonesIn) on = false;
        setOutputPin(i, on);
        if (on) {
            if (active[0]) strlcat(active, " + ", sizeof(active));
            strlcat(active, outputName(i), sizeof(active));
        }
    }
    setProperty("IOAudioHDAActiveOutput", active[0] ? active : "none");
    LOG("pins on: %s", active[0] ? active : "none");
}

void IOAudioHDAController::applyInputRoute(bool jack) {
    if (!micSwitch) return;
    const hda::InputPath &path = jack ? micJackPath : inputPaths[0];
    if (path.via) {
        sendVerb(path.codec, path.via, hda::kVerbSetConnectSelect, path.viaConnection, nullptr);
    } else {
        sendVerb(path.codec, path.adc, hda::kVerbSetConnectSelect, path.adcConnection, nullptr);
        if (hasInputVolume[0] && inputVolumeNode[0].inputAmp && inputVolumeNode[0].node == path.adc &&
            inputVolumeNode[0].index != path.adcConnection) {
            inputVolumeNode[0].index = path.adcConnection;
            if (inputEngines[0]) inputEngines[0]->restoreLevels();
        }
    }
    micJackActive = jack;
    LOG("input route: %s", jack ? "microphone jack" : "built-in microphone");
}

uint32_t IOAudioHDAController::dataSources(bool input, SInt32 *values, const char **names, uint32_t max) const {
    uint32_t count = 0;
    if (input) {
        if (splitInputs) return 0;
        if (micSwitch && max >= 2) {
            values[0] = kIOAudioSelectorControlSelectionValueInternalMicrophone; names[0] = lang().internalMic;
            values[1] = kIOAudioSelectorControlSelectionValueExternalMicrophone; names[1] = lang().externalMic;
            return 2;
        }
        if (!inputPathValid[0] || max < 1) return 0;
        values[0] = inputSourceValue(&names[0]);
        return 1;
    }
    if (splitOutputs) return 0;   // each output device has its own name, no selector

    // Menu order: line out, internal speakers, headphones.
    static const int order[3] = { 2, 0, 1 };
    const char *const labels[3] = { lang().speakers, lang().headphones, lang().lineOut };
    for (int i : order) {
        if (!outputPathValid[i] || count >= max) continue;
        values[count] = outputSourceValue(i);
        names[count] = labels[i];
        count++;
    }
    return count;
}

bool IOAudioHDAController::outputSource(int group, SInt32 *value, const char **name) const {
    if (!splitOutputs || group < 0 || group >= hda::kMaxOutputs || !outputPathValid[group]) return false;
    *value = outputSourceValue(group);
    *name = outputName(group);
    return true;
}

bool IOAudioHDAController::inputSource(int group, SInt32 *value, const char **name) const {
    if (!splitInputs || group < 0 || group >= hda::kMaxInputs || !inputPathValid[group]) return false;
    if (group == hda::kInputExternal) {
        *value = kIOAudioSelectorControlSelectionValueExternalMicrophone;
        *name = lang().externalMic;
    } else {
        *value = kIOAudioSelectorControlSelectionValueInternalMicrophone;
        *name = lang().internalMic;
    }
    return true;
}

UInt32 IOAudioHDAController::outputTerminalType(int group) const {
    if (!splitOutputs || group < 0 || group >= hda::kMaxOutputs || !outputPathValid[group]) return 0;
    switch (outputKind[group]) {
        case hda::kKindSpeaker:    return OUTPUT_SPEAKER;
        case hda::kKindHeadphones: return OUTPUT_HEADPHONES;
        case hda::kKindDigital:    return EXTERNAL_SPDIF_INTERFACE;
        case hda::kKindHDMI:       return EXTERNAL_DIGITAL_AUDIO_INTERFACE;
        default:                   return EXTERNAL_LINE_CONNECTOR;
    }
}

UInt32 IOAudioHDAController::inputTerminalType(int group) const {
    if (group < 0 || group >= hda::kMaxInputs || !inputPathValid[group]) return 0;
    return INPUT_MICROPHONE;
}

SInt32 IOAudioHDAController::inputSourceValue(const char **name) const {
    const hda::Codec *codec = findCodec(inputPaths[0].codec);
    const hda::Widget *pin = codec ? findWidget(codec, inputPaths[0].pin) : nullptr;
    if (pin && hda::pinDevice(pin->config) == hda::kPinDeviceLineIn) {
        *name = lang().lineIn;
        return kIOAudioSelectorControlSelectionValueLine;
    }
    if (pin && hda::pinConnectivity(pin->config) == hda::kPinConnectivityJack) {
        *name = lang().externalMic;
        return kIOAudioSelectorControlSelectionValueExternalMicrophone;
    }
    *name = lang().internalMic;
    return kIOAudioSelectorControlSelectionValueInternalMicrophone;
}

SInt32 IOAudioHDAController::currentDataSource(bool input) const {
    if (input && !micSwitch) {
        const char *name = nullptr;
        return inputSourceValue(&name);
    }
    if (input) {
        return micJackActive ? kIOAudioSelectorControlSelectionValueExternalMicrophone
                             : kIOAudioSelectorControlSelectionValueInternalMicrophone;
    }
    return outputSourceValue(activeOutput);
}

void IOAudioHDAController::selectDataSource(bool input, SInt32 value) {
    // Manual choice from the Sound menu; the next plug or unplug chooses again.
    if (input) {
        applyInputRoute(value == kIOAudioSelectorControlSelectionValueExternalMicrophone);
        return;
    }
    if (splitOutputs) return;     // one source per device: nothing to switch
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (outputPathValid[i] && outputSourceValue(i) == value) {
            applyOutputRoute(i);
            return;
        }
    }
}

void IOAudioHDAController::startJackDetection() {
    bool headphones = outputPathValid[1] && outputPresence[1];
    bool lineOut = outputPathValid[2] && outputPresence[2];
    bool extMic = splitInputs && inputPathValid[1] && hotplugExternalMic;
    if (!headphones && !lineOut && !micSwitch && !extMic) return;
    jackTimer = IOTimerEventSource::timerEventSource(this, jackTimerFired);
    if (!jackTimer || getWorkLoop()->addEventSource(jackTimer) != kIOReturnSuccess) {
        LOG("cannot create the jack timer");
        OSSafeReleaseNULL(jackTimer);
        return;
    }
    pollJacks();                        // apply the initial state right away
    syncHeadphoneDevice();
    syncExternalMicDevice();
    jackTimer->setTimeoutMS(250);
    char watched[96] = "";
    if (headphones) strlcat(watched, "headphones", sizeof(watched));
    if (lineOut) strlcat(watched, watched[0] ? " + line out" : "line out", sizeof(watched));
    if (micSwitch) strlcat(watched, watched[0] ? " + microphone" : "microphone", sizeof(watched));
    if (extMic) strlcat(watched, watched[0] ? " + external mic" : "external mic", sizeof(watched));
    setProperty("IOAudioHDAJackDetection", watched);
}

void IOAudioHDAController::jackTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    IOAudioHDAController *self = OSDynamicCast(IOAudioHDAController, owner);
    if (!self) return;
    self->pollJacks();
    self->syncHeadphoneDevice();
    self->syncExternalMicDevice();
    sender->setTimeoutMS(250);
}

// Adds the Headphones device when headphones are plugged in and removes it when they are
// unplugged, the way a USB sound card comes and goes. Called from the jack timer only, never
// during a power change (after wake, the next timer tick does it).
void IOAudioHDAController::syncHeadphoneDevice() {
    if (!hotplugHeadphones) return;
    bool wanted = outputPlugged[1];
    IOAudioHDAEngine *headphones = groupEngine[1];

    if (wanted && !headphones) {
        headphones = new IOAudioHDAEngine;
        if (!headphones || !headphones->initWithController(this, false, 1) ||
            activateAudioEngine(headphones) != kIOReturnSuccess) {
            LOG("cannot create the Headphones device");
            OSSafeReleaseNULL(headphones);
            hotplugHeadphones = false;      // do not retry every 250 ms
            return;
        }
        groupEngine[1] = headphones;
        setProperty("IOAudioHDAHeadphoneDevice", true);
        LOG("headphones plugged in: Headphones device added");
    } else if (!wanted && headphones) {
        groupEngine[1] = nullptr;
        headphones->stopAudioEngine();
        if (audioEngines) {
            unsigned int index = audioEngines->getNextIndexOfObject(headphones, 0);
            if (index != static_cast<unsigned int>(-1)) audioEngines->removeObject(index);
        }
        headphones->terminate();
        headphones->release();
        setProperty("IOAudioHDAHeadphoneDevice", false);
        LOG("headphones unplugged: Headphones device removed");
    }
}

void IOAudioHDAController::syncHDMIDevices(bool connected) {
    if (!splitOutputs || !hotplugHDMI) return;
    for (int k = 0; k < numMenuOutputs; k++) {
        int i = menuOrder[k];
        if (!outputPathValid[i] || outputKind[i] != hda::kKindHDMI) continue;
        IOAudioHDAEngine *hdmi = groupEngine[i];
        if (connected && !hdmi) {
            hdmi = new IOAudioHDAEngine;
            if (!hdmi || !hdmi->initWithController(this, false, i) ||
                activateAudioEngine(hdmi) != kIOReturnSuccess) {
                LOG("cannot create the %s device", outputName(i));
                OSSafeReleaseNULL(hdmi);
                continue;
            }
            groupEngine[i] = hdmi;
            setProperty("IOAudioHDAHDMIDevice", true);
            LOG("display connected: %s device added", outputName(i));
        } else if (!connected && hdmi) {
            groupEngine[i] = nullptr;
            hdmi->stopAudioEngine();
            if (audioEngines) {
                unsigned int index = audioEngines->getNextIndexOfObject(hdmi, 0);
                if (index != static_cast<unsigned int>(-1)) audioEngines->removeObject(index);
            }
            hdmi->terminate();
            hdmi->release();
            setProperty("IOAudioHDAHDMIDevice", false);
            LOG("display disconnected: %s device removed", outputName(i));
        }
    }
}

void IOAudioHDAController::syncExternalMicDevice() {
    if (!splitInputs || !hotplugExternalMic || !inputPathValid[1]) return;
    bool wanted = externalMicPlugged;
    IOAudioHDAEngine *extMic = inputEngines[1];

    if (wanted && !extMic) {
        extMic = new IOAudioHDAEngine;
        if (!extMic || !extMic->initWithController(this, true, 1) ||
            activateAudioEngine(extMic) != kIOReturnSuccess) {
            LOG("cannot create the External Microphone device");
            OSSafeReleaseNULL(extMic);
            hotplugExternalMic = false;
            return;
        }
        inputEngines[1] = extMic;
        setProperty("IOAudioHDAExternalMicDevice", true);
        LOG("headset/mic plugged in: External Microphone device added");
    } else if (!wanted && extMic) {
        inputEngines[1] = nullptr;
        extMic->stopAudioEngine();
        if (audioEngines) {
            unsigned int index = audioEngines->getNextIndexOfObject(extMic, 0);
            if (index != static_cast<unsigned int>(-1)) audioEngines->removeObject(index);
        }
        extMic->terminate();
        extMic->release();
        setProperty("IOAudioHDAExternalMicDevice", false);
        LOG("headset/mic unplugged: External Microphone device removed");
    }
}

void IOAudioHDAController::pollJacks() {
    bool changed = !jackStateKnown;
    for (int i = 1; i <= 2; i++) {               // headphones, line out
        if (!outputPathValid[i] || !outputPresence[i]) continue;
        bool plugged = readPresence(outputPaths[i].codec, outputPaths[i].pin, !jackStateKnown);
        if (!jackStateKnown) {
            outputPlugged[i] = plugged;
            outputDebounce[i] = 0;
        } else if (plugged != outputPlugged[i]) {
            if (++outputDebounce[i] >= 2) {
                outputPlugged[i] = plugged;
                outputDebounce[i] = 0;
                changed = true;
            }
        } else {
            outputDebounce[i] = 0;
        }
    }
    if (changed) {
        if (splitOutputs) {
            applySplitRoute();
        } else {
            int next = autoOutput();
            if (next >= 0) {
                applyOutputRoute(next);
                if (engine) engine->notifyDataSource(outputSourceValue(next));
            }
        }
    }

    if (micSwitch) {
        bool plugged = readPresence(micJackPath.codec, micJackPath.pin, !jackStateKnown);
        if (!jackStateKnown) {
            micPlugged = plugged;
            micDebounce = 0;
            applyInputRoute(plugged);
            if (inputEngines[0]) inputEngines[0]->notifyDataSource(currentDataSource(true));
        } else if (plugged != micPlugged) {
            if (++micDebounce >= 2) {
                micPlugged = plugged;
                micDebounce = 0;
                applyInputRoute(plugged);
                if (inputEngines[0]) inputEngines[0]->notifyDataSource(currentDataSource(true));
            }
        } else {
            micDebounce = 0;
        }
    }

    if (splitInputs && inputPathValid[1] && hotplugExternalMic) {
        bool plugged = externalMicFollowsHeadphones
            ? outputPlugged[1]
            : readPresence(inputPaths[1].codec, inputPaths[1].pin, !jackStateKnown);
        if (!jackStateKnown) {
            externalMicPlugged = plugged;
            extMicDebounce = 0;
            if (ctiaCoefEnabled) applyRealtekHeadsetCoef(inputPaths[1].codec, plugged);
        } else if (plugged != externalMicPlugged) {
            if (externalMicFollowsHeadphones || ++extMicDebounce >= 2) {
                externalMicPlugged = plugged;
                extMicDebounce = 0;
                if (ctiaCoefEnabled) applyRealtekHeadsetCoef(inputPaths[1].codec, plugged);
            }
        } else {
            extMicDebounce = 0;
        }
    }
    jackStateKnown = true;
}

// MARK: - Sleep and wake

IOReturn IOAudioHDAController::performPowerStateChange(IOAudioDevicePowerState oldPowerState,
                                                       IOAudioDevicePowerState newPowerState,
                                                       UInt32 *microsecondsUntilComplete) {
    IOReturn result = super::performPowerStateChange(oldPowerState, newPowerState, microsecondsUntilComplete);

    if (newPowerState == kIOAudioDeviceSleep) {
        // The engines are already paused by IOAudioFamily; stop polling, mask IRQs, then disable DPIB.
        if (jackTimer) jackTimer->cancelTimeout();
        if (displayTimer) displayTimer->cancelTimeout();
        if (interruptSource) interruptSource->disable();
        if (registers) write32(hda::kRegINTCTL, 0);
        OSBitAndAtomic(0u, &activeStreamIrqMask);
        OSBitAndAtomic(0u, &streamIrqPendingMask);
        disablePositionBuffer();
        quietOutputs();
        LOG("going to sleep");
    } else if (oldPowerState == kIOAudioDeviceSleep) {
        // Power was cut: the controller and the codec forgot everything. Rebuild it before
        // IOAudioFamily resumes the engines.
        restoreAfterWake();
    }
    return result;
}

// Before the power goes (sleep, shutdown, restart): the amplifiers are muted first, then the
// speaker amplifier (EAPD) and the pins are turned off, so that nothing is playing or amplified
// when the codec loses power: that moment pops in the speakers otherwise. Digital outputs
// (HDMI / DisplayPort) are left alone. Waking rebuilds everything (restoreAfterWake).
void IOAudioHDAController::quietOutputs() {
    if (!registers || !verbLock) return;
    constexpr uint32_t kMute = 0x80;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < hda::kMaxOutputs; i++) {
            if (!outputPathValid[i] || outputKind[i] == hda::kKindHDMI) continue;
            const hda::OutputPath &path = outputPaths[i];
            const hda::Codec *codec = findCodec(path.codec);
            const hda::Widget *pin = codec ? findWidget(codec, path.pin) : nullptr;
            if (!pin) continue;
            if (pass == 0) {
                const hda::Widget *chain[3] = { findWidget(codec, path.dac), path.via ? findWidget(codec, path.via) : nullptr, pin };
                for (const hda::Widget *widget : chain) {
                    if (widget && (widget->caps & hda::kWidgetCapsOutAmp)) {
                        sendVerb16(codec->address, widget->node, hda::kVerbSetAmpGainMute,
                                   hda::kAmpOutput | hda::kAmpLeft | hda::kAmpRight | kMute);
                    }
                }
            } else {
                if (pin->pinCaps & hda::kPinCapsEAPD) sendVerb(codec->address, pin->node, hda::kVerbSetEAPD, 0, nullptr);
                sendVerb(codec->address, pin->node, hda::kVerbSetPinControl, 0, nullptr);
            }
        }
        if (pass == 0) IOSleep(5);   // the amplifiers settle before the speaker amplifier goes off
    }
    for (int i = 0; i < hda::kMaxOutputs; i++) outputPinState[i] = -1;
    LOG("outputs muted and turned off before power down");
}

void IOAudioHDAController::restoreAfterWake() {
    if (!registers || !engine) return;
    LOG("waking up: restoring controller and codec");

    pciDevice->setMemoryEnable(true);
    pciDevice->setBusMasterEnable(true);
    if (pciVendor == 0x8086) applyIntelSettings();

    uint16_t codecMask = 0;
    if (!resetController(&codecMask) || !codecMask) {
        LOG("wake: controller reset failed (STATESTS=0x%04x)", codecMask);
        setState("wake-reset-failed");
        return;
    }
    // Realtek ALC295/ALC2xx codecs need settling time after S3 power loss before
    // AFG D0 and Class-D speaker amplifier EAPD verbs reliably latch.
    IOSleep(50);
    enablePositionBuffer();
    if (interruptSource) interruptSource->enable();

    if (displayPowerState() != 0) {
        for (uint32_t c = 0; c < numCodecs; c++) {
            if (!codecs[c]) continue;
            uint32_t vnode = intelVendorNode(codecs[c]->vendorID);
            if (vnode) showIntelDisplayPins(codecs[c]->address, vnode, nullptr, nullptr);
        }
    } else {
        LOG("wake: display power well 2 is off (DarkWake), deferring Intel HDMI codec setup");
    }

    // Same codec setup as at start; the widget graph and paths found at start are reused.
    setupOutputs();
    restoreCodecBootState();
    for (int i = 0; i < hda::kMaxOutputs; i++) dacUser[i] = -1;   // the engines re-attach when they resume
    if (splitOutputs) applySplitRoute();
    else              applyOutputRoute(activeOutput);

    // Re-assert speaker EAPD + PinControl + unmute after settling (fixes silent
    // internal speakers on Dell Realtek ALC295 after S3 wake).
    if (outputPathValid[0] && outputPinState[0] == 1) {
        const hda::OutputPath &spk = outputPaths[0];
        const hda::Codec *codec = findCodec(spk.codec);
        const hda::Widget *pin = codec ? findWidget(codec, spk.pin) : nullptr;
        if (codec && pin) {
            IOSleep(20);
            setPowerD0(codec, pin);
            if (pin->pinCaps & hda::kPinCapsEAPD) {
                sendVerb(spk.codec, spk.pin, hda::kVerbSetEAPD, hda::kEAPDEnable, nullptr);
                IOSleep(10);
            }
            sendVerb(spk.codec, spk.pin, hda::kVerbSetPinControl, hda::kPinControlOut, nullptr);
            if (pin->caps & hda::kWidgetCapsOutAmp) unmuteOutputAmp(codec, pin);
            LOG("wake: speaker EAPD + pin 0x%02x re-asserted", spk.pin);
        }
    }
    for (int g = 0; g < hda::kMaxInputs; g++) {
        if (inputPathValid[g] && (g == 0 || splitInputs)) setupInput(g);
    }
    if (micSwitch) setupMicJack();
    disableUnusedPins();

    // Levels chosen by the user, then the jack routing (re-read from scratch).
    if (splitOutputs) {
        for (int i = 0; i < hda::kMaxOutputs; i++) if (groupEngine[i]) { groupEngine[i]->resetIRQFallback(); groupEngine[i]->restoreLevels(); }
    } else {
        engine->resetIRQFallback();
        engine->restoreLevels();
    }
    for (int g = 0; g < hda::kMaxInputs; g++) {
        if (inputEngines[g]) { inputEngines[g]->resetIRQFallback(); inputEngines[g]->restoreLevels(); }
    }
    jackStateKnown = false;
    if (jackTimer) {
        pollJacks();
        jackTimer->setTimeoutMS(250);
    }
    if (displayTimer) {
        displaySignature = 0;           // the codec forgot its device selection: route again
        if (displayPowerState() != 0) routeDisplayAudio();
        else LOG("wake: display power well 2 is off, deferring routeDisplayAudio");
        displayTimer->setTimeoutMS(1000);
    }

    bool anyInput = inputEngines[0] != nullptr || inputEngines[1] != nullptr;
    setState(anyInput ? "engine-active-in-out" : "engine-active");
    publishCodecDiag("IOAudioHDAWakeRegs");
    LOG("wake: restored");
}

// MARK: - DMA Position Buffer (DPIB), Converter Latency & MSI/IOC Interrupts

void IOAudioHDAController::setupPositionBuffer() {
    posBuffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone, 4096, 0x00000000FFFFF000ULL);
    if (!posBuffer) return;
    if (posBuffer->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(posBuffer);
        return;
    }
    bzero(posBuffer->getBytesNoCopy(), 4096);

    posCommand = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, 0, IODMACommand::kMapped, 0, 1, dmaMapper);
    if (!posCommand || posCommand->setMemoryDescriptor(posBuffer) != kIOReturnSuccess) {
        releasePositionBuffer();
        return;
    }
    IODMACommand::Segment64 seg {};
    UInt64 off = 0;
    UInt32 numSeg = 1;
    if (posCommand->gen64IOVMSegments(&off, &seg, &numSeg) != kIOReturnSuccess || numSeg != 1 || seg.fLength < 4096) {
        releasePositionBuffer();
        return;
    }
    posBusAddress = seg.fIOVMAddr;
    posEntries = reinterpret_cast<volatile uint32_t *>(posBuffer->getBytesNoCopy());
    enablePositionBuffer();
}

void IOAudioHDAController::enablePositionBuffer() {
    if (!registers || !posBusAddress || !posEntries) return;
    bzero(const_cast<uint32_t *>(posEntries), 4096);
    for (uint32_t s = 0; s < kMaxStreams; s++) dpibSeenNonZero[s] = false;
    write32(hda::kRegDPUBASE, static_cast<uint32_t>(posBusAddress >> 32));
    write32(hda::kRegDPLBASE, (static_cast<uint32_t>(posBusAddress) & ~0x7Fu) | hda::kDPLBASEEnable);
    dpibEnabled = true;
}

void IOAudioHDAController::disablePositionBuffer() {
    dpibEnabled = false;
    for (uint32_t s = 0; s < kMaxStreams; s++) dpibSeenNonZero[s] = false;
    if (registers) {
        write32(hda::kRegDPLBASE, 0);
        write32(hda::kRegDPUBASE, 0);
    }
}

void IOAudioHDAController::releasePositionBuffer() {
    disablePositionBuffer();
    if (posCommand) {
        posCommand->clearMemoryDescriptor();
        OSSafeReleaseNULL(posCommand);
    }
    if (posBuffer) {
        posBuffer->complete();
        OSSafeReleaseNULL(posBuffer);
    }
    posBusAddress = 0;
    posEntries = nullptr;
}

uint32_t IOAudioHDAController::readStreamPosition(uint32_t sdIndex) const {
    if (dpibEnabled && posEntries && sdIndex < kMaxStreams) {
        uint32_t dpib = OSSwapLittleToHostInt32(posEntries[sdIndex * 2u]);
        if (dpib != 0) {
            dpibSeenNonZero[sdIndex] = true;
            return dpib;
        }
        if (dpibSeenNonZero[sdIndex]) return 0;
    }
    uint32_t sd = hda::kRegSDBase + sdIndex * hda::kSDSize;
    return read32(sd + hda::kSDLPIB);
}

uint32_t IOAudioHDAController::getConverterDelayFrames(bool input, int group) const {
    const hda::Codec *codec = nullptr;
    const hda::Widget *conv = nullptr;
    if (input) {
        if (group >= 0 && group < hda::kMaxInputs && inputPathValid[group]) {
            codec = findCodec(inputPaths[group].codec);
            conv = codec ? findWidget(codec, inputPaths[group].adc) : nullptr;
        }
    } else if (group >= 0 && group < hda::kMaxOutputs && outputPathValid[group]) {
        codec = findCodec(outputPaths[group].codec);
        conv = codec ? findWidget(codec, outputPaths[group].dac) : nullptr;
    }
    return conv ? ((conv->caps >> 16) & 0xFu) : 0u;
}

void IOAudioHDAController::setupInterrupts() {
    char dummy[8];
    if (PE_parse_boot_argn("-iahdapolling", dummy, sizeof(dummy))) {
        setProperty("IOAudioHDAInterrupts", "Timer (5 ms, forced by -iahdapolling)");
        LOG("hardware interrupts disabled by -iahdapolling, using 5 ms timer");
        return;
    }

    int msiIndex = -1;
    int legacyIndex = -1;
    for (int index = 0; index < 8; index++) {
        int type = 0;
        if (pciDevice->getInterruptType(index, &type) != kIOReturnSuccess) break;
        if (type & kIOInterruptTypePCIMessaged) {
            if (msiIndex < 0) msiIndex = index;
        } else {
            if (legacyIndex < 0) legacyIndex = index;
        }
    }

    int chosen = (msiIndex >= 0) ? msiIndex : legacyIndex;
    if (chosen < 0) {
        setProperty("IOAudioHDAInterrupts", "Timer (5 ms, no PCI IRQ)");
        return;
    }

    interruptSource = IOFilterInterruptEventSource::filterInterruptEventSource(
        this, interruptOccurred, interruptFilter, pciDevice, chosen);
    if (!interruptSource || !getWorkLoop() || getWorkLoop()->addEventSource(interruptSource) != kIOReturnSuccess) {
        OSSafeReleaseNULL(interruptSource);
        setProperty("IOAudioHDAInterrupts", "Timer (5 ms, IRQ registration failed)");
        return;
    }

    interruptSource->enable();
    const bool isMSI = (chosen == msiIndex);
    setProperty("IOAudioHDAInterrupts", isMSI ? "MSI (IOC)" : "IRQ (IOC)");
    LOG("hardware DMA interrupts ready (%s, source %d)", isMSI ? "MSI" : "legacy IRQ", chosen);
}

void IOAudioHDAController::attachStreamInterrupt(uint32_t sdIndex, IOAudioHDAEngine *eng) {
    if (!interruptSource || !registers || sdIndex >= totalStreams || sdIndex >= kMaxStreams) return;
    streamEngines[sdIndex] = eng;
    uint32_t bit = 1u << sdIndex;
    OSBitAndAtomic(~bit, &streamIrqPendingMask);
    OSBitOrAtomic(bit, &activeStreamIrqMask);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    write32(hda::kRegINTCTL, hda::kINTCTLGlobal | activeStreamIrqMask);
}

void IOAudioHDAController::detachStreamInterrupt(uint32_t sdIndex, IOAudioHDAEngine *eng) {
    if (sdIndex >= kMaxStreams) return;
    uint32_t bit = 1u << sdIndex;
    OSBitAndAtomic(~bit, &activeStreamIrqMask);
    OSBitAndAtomic(~bit, &streamIrqPendingMask);
    if (streamEngines[sdIndex] == eng) streamEngines[sdIndex] = nullptr;
    if (registers) {
        uint32_t mask = activeStreamIrqMask;
        write32(hda::kRegINTCTL, mask ? (hda::kINTCTLGlobal | mask) : 0u);
    }
}

bool IOAudioHDAController::interruptFilter(OSObject *owner, IOFilterInterruptEventSource *sender) {
    IOAudioHDAController *self = static_cast<IOAudioHDAController *>(owner);
    if (!self || !self->registers) return false;

    uint64_t now = 0;
    clock_get_uptime(&now);

    uint32_t intsts = self->read32(hda::kRegINTSTS);
    if (!(intsts & hda::kINTSTSGlobal)) return false;

    uint32_t sis = intsts & hda::kINTSTSStreamMask & self->activeStreamIrqMask;
    if (!sis) return false;

    bool wakeWorkLoop = false;
    uint32_t limit = self->totalStreams;
    for (uint32_t s = 0; s < limit && sis; s++) {
        uint32_t bit = 1u << s;
        if (!(sis & bit)) continue;
        sis &= ~bit;

        uint32_t sd = hda::kRegSDBase + s * hda::kSDSize;
        uint8_t sts = self->read8(sd + hda::kSDSTS);
        if (sts & hda::kSDSTSBCIS) {
            self->write8(sd + hda::kSDSTS, hda::kSDSTSBCIS);
            uint32_t lpib = self->readStreamPosition(s);
            uint32_t seq = __atomic_load_n(&self->streamIrqSeq[s], __ATOMIC_RELAXED);
            __atomic_store_n(&self->streamIrqSeq[s], seq + 1u, __ATOMIC_RELEASE);
            self->streamIrqRawNow[s] = now;
            self->streamIrqRawLpib[s] = lpib;
            __atomic_store_n(&self->streamIrqSeq[s], seq + 2u, __ATOMIC_RELEASE);
            OSBitOrAtomic(bit, &self->streamIrqPendingMask);
            wakeWorkLoop = true;
        }
    }
    return wakeWorkLoop;
}

void IOAudioHDAController::interruptOccurred(OSObject *owner, IOInterruptEventSource *sender, int count) {
    IOAudioHDAController *self = OSDynamicCast(IOAudioHDAController, owner);
    if (!self) return;

    uint32_t pending = self->streamIrqPendingMask;
    while (pending) {
        for (uint32_t s = 0; s < self->totalStreams && pending; s++) {
            uint32_t bit = 1u << s;
            if (!(pending & bit)) continue;
            pending &= ~bit;
            OSBitAndAtomic(~bit, &self->streamIrqPendingMask);
            uint64_t now = 0;
            uint32_t lpib = 0;
            bool consistent = false;
            for (int tries = 0; tries < 8; tries++) {
                uint32_t s1 = __atomic_load_n(&self->streamIrqSeq[s], __ATOMIC_ACQUIRE);
                if (s1 & 1u) continue;
                now = self->streamIrqRawNow[s];
                lpib = self->streamIrqRawLpib[s];
                uint32_t s2 = __atomic_load_n(&self->streamIrqSeq[s], __ATOMIC_ACQUIRE);
                if (s1 == s2) { consistent = true; break; }
            }
            if (!consistent) continue;
            IOAudioHDAEngine *eng = self->streamEngines[s];
            if (eng) eng->handleInterruptWrap(now, lpib);
        }
        pending = self->streamIrqPendingMask;
    }
}

// MARK: - macOS IOAudioFamily graft
//
// IOAudioHDA embeds IOAudioFamily with renamed classes (IOAudioHDA_IOAudioEngine, ...), so macOS's
// own IOAudioFamily still loads and USB audio (AppleUSBAudio) keeps working. Core Audio, however,
// only looks for objects of macOS's classes (IOAudioEngine, IOAudioStream, ...). Once macOS's
// IOAudioFamily is in memory, each renamed class gets macOS's class as its parent class in the
// kernel's class table: our objects then also count as IOAudioEngine, IOAudioStream, ..., while
// all the code that runs stays ours. Nothing of macOS's IOAudioFamily is called or modified.

bool IOAudioHDAController::startFamilyWait() {
    familyLoadCall = thread_call_allocate(requestFamilyLoad, this);
    familyTimer = IOTimerEventSource::timerEventSource(this, familyTimerFired);
    if (!familyTimer || getWorkLoop()->addEventSource(familyTimer) != kIOReturnSuccess) {
        LOG("cannot create the IOAudioFamily timer");
        OSSafeReleaseNULL(familyTimer);
        return false;
    }
    LOG("waiting for macOS IOAudioFamily");
    familyTimer->setTimeoutMS(1000);
    return true;
}

void IOAudioHDAController::requestFamilyLoad(thread_call_param_t owner, thread_call_param_t) {
    IOAudioHDAController *self = static_cast<IOAudioHDAController *>(owner);
    OSReturn result = OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily");
    if (result != self->familyLoadResult) {   // log only when the answer changes
        IOLog("IOAudioHDA: load request for com.apple.iokit.IOAudioFamily: 0x%x\n", result);
    }
    self->familyLoadResult = result;
    self->release();                     // taken when the request was queued
}

void IOAudioHDAController::familyTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    IOAudioHDAController *self = OSDynamicCast(IOAudioHDAController, owner);
    if (!self) return;
    self->familyWaitTicks++;

    int graft = self->graftAppleFamily();
    if (graft > 0) {
        self->setProperty("IOAudioHDAFamily", "macOS IOAudioFamily (grafted)");
        if (self->waitForIntelGraphics() || self->waitForRadeonDisplays()) {
            sender->setTimeoutMS(1000);
            return;
        }
        if (self->startHardware()) self->createAudioDevices();
        return;                          // done, the timer is not armed again
    }
    if (graft < 0) {
        self->setProperty("IOAudioHDAFamily", "graft refused");
        self->setState("graft-failed");
        return;
    }

    // Not loaded yet (one tick = 1 s): ask the kernel for it once after 2 s. Before macOS has mounted its boot
    // volume, the answer is kOSKextReturnDeferred: the request is queued until the kext daemon
    // runs, so asking again is useless. A queued request is only renewed every 60 s, a failed
    // one every 30 s, which keeps the kernel quiet while it is still looking for its root device.
    if (self->familyLoadCall && self->familyWaitTicks >= self->familyNextRequest) {
        self->familyNextRequest = self->familyWaitTicks +
            (self->familyLoadResult == kOSKextReturnDeferred || self->familyWaitTicks == 2 ? 60u : 30u);
        self->retain();
        if (thread_call_enter(self->familyLoadCall)) self->release();   // already queued
    }
    if (self->familyWaitTicks % 60 == 0) {
        LOG("still waiting for macOS IOAudioFamily (%u s)", self->familyWaitTicks);
    }
    sender->setTimeoutMS(1000);   // one check per second
}

// Returns 1 when grafted, 0 when macOS's IOAudioFamily is not loaded yet, -1 when refused.
int IOAudioHDAController::graftAppleFamily() {
    // The user clients are grafted too: Core Audio's sandbox only lets coreaudiod open
    // IOAudioEngineUserClient and IOAudioControlUserClient.
    static const char *const appleNames[] = {
        "IOAudioDevice", "IOAudioEngine", "IOAudioStream", "IOAudioPort", "IOAudioControl",
        "IOAudioEngineUserClient", "IOAudioControlUserClient",
    };
    // The macros of IOAudioFamilyCompat.h turn these into our renamed classes.
    const OSMetaClass *const ours[7] = {
        IOAudioDevice::metaClass, IOAudioEngine::metaClass, IOAudioStream::metaClass,
        IOAudioPort::metaClass, IOAudioControl::metaClass,
        IOAudioEngineUserClient::metaClass, IOAudioControlUserClient::metaClass,
    };
    constexpr size_t count = 7;
    static_assert(sizeof(appleNames) / sizeof(appleNames[0]) == count, "graft tables differ");
    const OSMetaClass *apple[count] {};

    for (size_t i = 0; i < count; i++) {
        const OSSymbol *name = OSSymbol::withCString(appleNames[i]);
        if (!name) return 0;
        apple[i] = OSMetaClass::getMetaClassWithName(name);
        name->release();
        if (!apple[i]) return 0;                         // macOS IOAudioFamily not loaded yet
    }

    // The graft is global (the classes are shared by every IOAudioHDA controller, such as the
    // analog controller and the HDMI one): the first controller does it, and it is done once.
    static volatile UInt32 sGraftBusy = 0;
    static bool sGrafted = false;
    if (!OSCompareAndSwap(0, 1, &sGraftBusy)) return 0;   // another controller is grafting: next tick
    if (sGrafted) {
        OSCompareAndSwap(1, 0, &sGraftBusy);
        return 1;
    }

    // Check everything before changing anything: same parent class as ours, and the parent
    // pointer found where OSMetaClass keeps it (after the vtable and the reserved pointer).
    const OSMetaClass **links[count] {};
    for (size_t i = 0; i < count; i++) {
        if (apple[i] == ours[i] || apple[i]->getSuperClass() != ours[i]->getSuperClass()) {
            LOG("graft refused: %s does not have the expected parent class", appleNames[i]);
            OSCompareAndSwap(1, 0, &sGraftBusy);
            return -1;
        }
        links[i] = reinterpret_cast<const OSMetaClass **>(
            reinterpret_cast<uintptr_t>(ours[i]) + 2 * sizeof(void *));
        if (*links[i] != ours[i]->getSuperClass()) {
            LOG("graft refused: unexpected OSMetaClass layout");
            OSCompareAndSwap(1, 0, &sGraftBusy);
            return -1;
        }
    }

    for (size_t i = 0; i < count; i++) {
        // Keep the instance counts balanced for objects that already exist (this controller).
        if (ours[i]->getInstanceCount() > 0) apple[i]->instanceConstructed();
        *links[i] = apple[i];
    }
    sGrafted = true;
    OSCompareAndSwap(1, 0, &sGraftBusy);
    LOG("grafted onto macOS IOAudioFamily after %u s", familyWaitTicks);
    return 1;
}
