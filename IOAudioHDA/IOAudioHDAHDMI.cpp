//
//  IOAudioHDAHDMI.cpp
//  IOAudioHDA
//
//  HDMI and DisplayPort outputs: Intel display codecs and AMD graphics codecs.
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#include "IOAudioHDAController.hpp"
#include "IOAudioHDAEngine.hpp"
#include "HDARegisters.hpp"

#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/graphics/IOFramebuffer.h>
#include <IOKit/pci/IOPCIDevice.h>
#include <libkern/libkern.h>

#define LOG(fmt, ...) IOLog("IOAudioHDA: " fmt "\n", ##__VA_ARGS__)

// MARK: - HDMI and DisplayPort

// HDMI / DisplayPort pins with a display connected. The graphics driver tells the codec when a
// display is there (presence) and gives it the display's description (ELD: name, HDMI or DP).
// Only pins with a display at start get a device. Publishes IOAudioHDAHDMI.
int IOAudioHDAController::detectDigitalSinks(hda::DigitalSink *sinks) {
    int count = 0;
    char summary[512] = "";
    for (uint32_t c = 0; c < numCodecs; c++) {
        const hda::Codec *codec = codecs[c];
        bool woken = false;
        for (uint32_t w = 0; w < codec->numWidgets; w++) {
            const hda::Widget *pin = &codec->widgets[w];
            if (!hda::isOutputPin(pin) || hda::pinDevice(pin->config) != hda::kPinDeviceDigitalOut) continue;
            if (hda::pinConnectivity(pin->config) == hda::kPinConnectivityNone) continue;
            if (!(pin->caps & hda::kWidgetCapsDigital) && !(pin->pinCaps & (hda::kPinCapsHDMI | hda::kPinCapsDP))) continue;
            if (!woken) {
                sendVerb(codec->address, codec->audioGroup, hda::kVerbSetPowerState, 0, nullptr);
                IOSleep(10);
                woken = true;
            }
            // Like Linux: the pin is powered and enabled as an output before its sense is read.
            setPowerD0(codec, pin);
            sendVerb(codec->address, pin->node, hda::kVerbSetPinControl, hda::kPinControlOut, nullptr);
            IOSleep(20);
            if (pin->pinCaps & hda::kPinCapsTrigger) {
                sendVerb(codec->address, pin->node, hda::kVerbExecutePinSense, 0, nullptr);
                IOSleep(5);
            }
            uint32_t sense = 0;
            sendVerb(codec->address, pin->node, hda::kVerbGetPinSense, 0, &sense);
            bool present = (sense & hda::kPinSensePresence) != 0;
            bool eldValid = (sense & hda::kPinSenseELDValid) != 0;

            char item[128];
            if (present && count < hda::kMaxSinks) {
                hda::DigitalSink *sink = &sinks[count];
                sink->codec = static_cast<uint8_t>(codec->address);
                sink->pin = pin->node;
                sink->displayPort = (pin->pinCaps & hda::kPinCapsDP) && !(pin->pinCaps & hda::kPinCapsHDMI);
                sink->name[0] = 0;
                bool eld = eldValid && readELD(codec->address, pin->node, sink);
                if (!sink->name[0]) strlcpy(sink->name, sink->displayPort ? "DisplayPort" : "HDMI", sizeof(sink->name));
                snprintf(item, sizeof(item), "%scodec %u pin 0x%02x: %s (%s%s, sense 0x%08x)", summary[0] ? "; " : "",
                         codec->address, pin->node, sink->name, sink->displayPort ? "DisplayPort" : "HDMI",
                         eld ? "" : ", no ELD", sense);
                count++;
            } else {
                snprintf(item, sizeof(item), "%scodec %u pin 0x%02x: %s (sense 0x%08x)", summary[0] ? "; " : "",
                         codec->address, pin->node, present ? "display (no converter left)" : "no display", sense);
            }
            strlcat(summary, item, sizeof(summary));
        }
    }
    // No display announced through the codec: the graphics driver may still send audio on the
    // port without telling the codec. One "HDMI" output then plays on every HDMI / DP pin the
    // firmware declares as a jack.
    // An Intel display codec only plays through the Intel graphics: without an Intel framebuffer
    // (displays on another graphics card), it gets no output.
    bool intelDisplays = hasIntelFramebuffer();
    // Radeon with two or more displays already lit: one output per display, named after it, so
    // each can be chosen in Sound settings. It needs a stream descriptor each; with fewer, or
    // with a single display, the one output on every pin stays as it was.
    if (pciVendor == 0x1002) {
        hda::DigitalSink found[hda::kMaxSinks];
        int displays = findRadeonDisplays(found, 4);   // routeDisplayAudio follows four displays
        uint32_t streams = (read16(hda::kRegGCAP) >> 12) & 0xF;
        if (displays >= 2 && static_cast<uint32_t>(displays) <= streams) {
            numMirrorPins = 0;
            // The displays the graphics driver lists replace what the pins announced: the codec
            // gives AMD displays no name, and a lit display may not be announced on its pin.
            for (int i = 0; i < displays; i++) {
                sinks[i].codec = found[i].codec;
                sinks[i].pin = found[i].pin;
                sinks[i].displayPort = found[i].displayPort;
                strlcpy(sinks[i].name, found[i].name, sizeof(sinks[i].name));
                char item[128];
                snprintf(item, sizeof(item), "%scodec %u pin 0x%02x: %s (%s, one output per display)",
                         summary[0] ? "; " : "", sinks[i].codec, sinks[i].pin, sinks[i].name,
                         sinks[i].displayPort ? "DisplayPort" : "HDMI");
                strlcat(summary, item, sizeof(summary));
            }
            count = displays;
        }
    }
    if (!count) {
        int declared = 0;
        for (uint32_t c = 0; c < numCodecs; c++) {
            const hda::Codec *codec = codecs[c];
            if (!intelDisplays && (codec->vendorID >> 16) == 0x8086) continue;
            for (uint32_t w = 0; w < codec->numWidgets; w++) {
                const hda::Widget *pin = &codec->widgets[w];
                if (!hda::isOutputPin(pin) || hda::pinDevice(pin->config) != hda::kPinDeviceDigitalOut) continue;
                if (hda::pinConnectivity(pin->config) != hda::kPinConnectivityJack) continue;
                if (!(pin->caps & hda::kWidgetCapsDigital) && !(pin->pinCaps & (hda::kPinCapsHDMI | hda::kPinCapsDP))) continue;
                declared++;
            }
        }
        // One "HDMI" output for all of them: the first pin is its path, the others follow the
        // same stream, so the sound reaches whichever port the display is on.
        numMirrorPins = 0;
        for (uint32_t c = 0; c < numCodecs; c++) {
            const hda::Codec *codec = codecs[c];
            if (!intelDisplays && (codec->vendorID >> 16) == 0x8086) {
                strlcat(summary, summary[0] ? "; " : "", sizeof(summary));
                strlcat(summary, "Intel HDMI codec skipped: no Intel display", sizeof(summary));
                continue;
            }
            for (uint32_t w = 0; w < codec->numWidgets; w++) {
                const hda::Widget *pin = &codec->widgets[w];
                if (!hda::isOutputPin(pin) || hda::pinDevice(pin->config) != hda::kPinDeviceDigitalOut) continue;
                if (hda::pinConnectivity(pin->config) != hda::kPinConnectivityJack) continue;
                if (!(pin->caps & hda::kWidgetCapsDigital) && !(pin->pinCaps & (hda::kPinCapsHDMI | hda::kPinCapsDP))) continue;
                if (!count) {
                    hda::DigitalSink *sink = &sinks[0];
                    sink->codec = static_cast<uint8_t>(codec->address);
                    sink->pin = pin->node;
                    sink->displayPort = false;
                    strlcpy(sink->name, "HDMI", sizeof(sink->name));
                    if (pciVendor == 0x1002) {   // Radeon: the display's own name when it is already known
                        char monitor[hda::kNameSize] = "";
                        int seen = 0;
                        if (findMonitorNames(monitor, sizeof(monitor), &seen) > 0) strlcpy(sink->name, monitor, sizeof(sink->name));
                    }
                    count = 1;
                } else if (numMirrorPins < hda::kMaxSinks) {
                    mirrorPins[numMirrorPins][0] = static_cast<uint8_t>(codec->address);
                    mirrorPins[numMirrorPins][1] = pin->node;
                    numMirrorPins++;
                }
            }
        }
        if (count) {
            char note[64];
            snprintf(note, sizeof(note), "%sone HDMI output on %d pin%s (no announcement)", summary[0] ? "; " : "",
                     declared, declared > 1 ? "s" : "");
            strlcat(summary, note, sizeof(summary));
        }
    }

    if (summary[0]) {
        setProperty("IOAudioHDAHDMI", summary);
        LOG("IOAudioHDAHDMI %s", summary);
    }
    return count;
}

// Intel display codecs (Haswell and later) show one converter and one pin until their vendor
// widget turns the others on. That widget is not in the widget list; its node depends on the
// generation. Bit 0 shows all pins and converters; the other bits are left as the firmware set
// them. Done before the widgets are read. Published as IOAudioHDAIntelHDMI.
uint32_t IOAudioHDAController::intelVendorNode(uint32_t vendorID) {
    if ((vendorID >> 16) != 0x8086) return 0;
    uint32_t device = vendorID & 0xFFFF;
    if (device == 0x2800 || device == 0x280C || device == 0x280D) return 11;    // Gemini Lake
    if (device >= 0x2807 && device <= 0x280B) return 8;                         // Haswell to Kaby Lake
    if (device == 0x280F || (device >= 0x2812 && device <= 0x2824 && device != 0x2813 &&
                             device != 0x2817 && device != 0x2821)) return 2;     // Ice Lake and later
    return 0;
}

bool IOAudioHDAController::showIntelDisplayPins(uint32_t address, uint32_t node, uint32_t *before, uint32_t *after) {
    uint32_t value = 0;
    if (!sendVerb(address, node, hda::kVerbIntelGetVendor, 0, &value) || value == 0xFFFFFFFFu) return false;
    if (before) *before = value;
    if (!(value & hda::kIntelEnableAllPins)) {
        sendVerb(address, node, hda::kVerbIntelSetVendor, (value | hda::kIntelEnableAllPins) & 0xFF, nullptr);
        IOSleep(10);
        sendVerb(address, node, hda::kVerbIntelGetVendor, 0, &value);
    }
    if (after) *after = value;
    return true;
}

void IOAudioHDAController::enableIntelHDMICodec(uint32_t address, uint32_t vendorID) {
    uint32_t node = intelVendorNode(vendorID);
    uint32_t before = 0, after = 0;
    if (!node || !showIntelDisplayPins(address, node, &before, &after)) return;
    char text[80];
    snprintf(text, sizeof(text), "vendor node %u: 0x%08x -> 0x%08x", node, before, after);
    setProperty("IOAudioHDAIntelHDMI", text);
    LOG("Intel HDMI %s", text);
}

// Some Intel display codecs answer an empty connection list for their digital pins. Their pins
// all reach every converter of the codec, in node order, so the list is rebuilt from the
// converters the codec has. Called once all widgets are read; their lines (lines[w]) get the list.
void IOAudioHDAController::fixIntelDisplayConnections(hda::Codec *codec, OSArray *lines) {
    if (!intelVendorNode(codec->vendorID)) return;
    uint8_t converters[hda::kMaxConnections];
    uint32_t numConverters = 0;
    for (uint32_t w = 0; w < codec->numWidgets && numConverters < hda::kMaxConnections; w++) {
        if (codec->widgets[w].type == hda::kWidgetAudioOut) converters[numConverters++] = codec->widgets[w].node;
    }
    for (uint32_t w = 0; w < codec->numWidgets; w++) {
        hda::Widget &pin = codec->widgets[w];
        if (pin.type != hda::kWidgetPin || !(pin.caps & hda::kWidgetCapsDigital) || pin.numConnections) continue;
        uint32_t length = 0;
        if (!getParameter(codec->address, pin.node, hda::kParamConnListLength, &length)) continue;
        length &= 0x7F;
        if (!length) continue;
        for (uint32_t k = 0; k < length && k < numConverters; k++) pin.connections[pin.numConnections++] = converters[k];
        if (!pin.numConnections) continue;
        char list[96] = " conn=";
        for (uint32_t k = 0; k < pin.numConnections; k++) {
            char item[8];
            snprintf(item, sizeof(item), "%s0x%02x", k ? "," : "", pin.connections[k]);
            strlcat(list, item, sizeof(list));
        }
        LOG("codec #%u pin 0x%02x: empty connection list, rebuilt as%s", codec->address, pin.node, list);
        OSString *old = lines ? OSDynamicCast(OSString, lines->getObject(w)) : nullptr;
        if (old) {
            char line[256];
            strlcpy(line, old->getCStringNoCopy(), sizeof(line));
            strlcat(line, list, sizeof(line));
            OSString *entry = OSString::withCString(line);
            if (entry) {
                lines->replaceObject(w, entry);
                entry->release();
            }
        }
    }
}

// The display's description (ELD): its name and whether it is DisplayPort.
bool IOAudioHDAController::readELD(uint32_t codecAddress, uint32_t node, hda::DigitalSink *sink) {
    uint32_t size = 0;
    sendVerb(codecAddress, node, hda::kVerbGetHDMIDipSize, hda::kDipSizeELDBuffer, &size);
    size &= 0xFF;
    if (size < 20) size = 128;
    uint8_t eld[256] = {};
    for (uint32_t i = 0; i < size; i++) {
        uint32_t value = 0;
        if (!sendVerb(codecAddress, node, hda::kVerbGetHDMIELDData, i, &value) || !(value & 0x80000000u)) {
            if (i < 20) return false;   // not even the fixed part
            break;
        }
        eld[i] = static_cast<uint8_t>(value & 0xFF);
    }
    uint32_t version = eld[0] >> 3;
    if (version != 2 && version != 31) return false;
    sink->displayPort = ((eld[5] >> 2) & 0x3) == 1;
    uint32_t nameLength = eld[4] & 0x1F;
    if (nameLength > 16) nameLength = 16;
    uint32_t n = 0;
    for (uint32_t i = 0; i < nameLength && 20 + i < size; i++) {
        uint8_t ch = eld[20 + i];
        if (ch < 0x20 || ch > 0x7E) break;
        sink->name[n++] = static_cast<char>(ch);
    }
    while (n && sink->name[n - 1] == ' ') n--;
    sink->name[n] = 0;
    return true;
}

// The other HDMI pins of the single "HDMI" output: each gets a free digital converter.
void IOAudioHDAController::setupMirrors(const hda::Codec *const *codecRefs) {
    mirrorGroup = -1;
    numMirrors = 0;
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (outputPathValid[i] && outputKind[i] == hda::kKindHDMI) { mirrorGroup = i; break; }
    }
    if (mirrorGroup < 0 || !splitOutputs) return;
    for (int m = 0; m < numMirrorPins && numMirrors < hda::kMaxSinks; m++) {
        const hda::Codec *codec = nullptr;
        for (uint32_t c = 0; c < numCodecs && c < hda::kMaxCodecs; c++) {
            if (codecRefs[c]->address == mirrorPins[m][0]) codec = codecRefs[c];
        }
        const hda::Widget *pin = codec ? findWidget(codec, mirrorPins[m][1]) : nullptr;
        if (!pin) continue;
        hda::NodeSet used;
        for (int i = 0; i < hda::kMaxOutputs; i++) {
            if (outputPathValid[i] && outputPaths[i].codec == codec->address) used.add(outputPaths[i].dac);
        }
        for (int k = 0; k < numMirrors; k++) if (mirrorPaths[k].codec == codec->address) used.add(mirrorPaths[k].dac);
        hda::OutputPath path {};
        if (!hda::findPinPath(codec, pin, true, &path, &used, nullptr)) continue;
        mirrorPaths[numMirrors++] = path;
    }
    char text[160] = "";
    for (int k = 0; k < numMirrors; k++) {
        char item[32];
        snprintf(item, sizeof(item), "%sPin 0x%02x", k ? " " : "", mirrorPaths[k].pin);
        strlcat(text, item, sizeof(text));
    }
    if (text[0]) {
        setProperty("IOAudioHDAHDMIMirrors", text);
        LOG("HDMI output also on %s", text);
    }
}

// HDMI output: two channels, and the audio InfoFrame that tells the display what it receives.
void IOAudioHDAController::setupHDMI(int index) {
    setupHDMIPath(outputPaths[index], outputDP[index]);
    if (index == mirrorGroup) {
        for (int k = 0; k < numMirrors; k++) setupHDMIPath(mirrorPaths[k], pinIsDisplayPort(mirrorPaths[k].codec, mirrorPaths[k].pin));
    }
}

void IOAudioHDAController::setupHDMIPath(const hda::OutputPath &path, bool displayPort) {
    const hda::Codec *codec = findCodec(path.codec);
    if (!codec) return;
    sendVerb(codec->address, path.dac, hda::kVerbSetCvtChanCount, 1, nullptr);   // 2 channels
    if ((codec->vendorID >> 16) == 0x1002) setupAMDChannels(codec->address, path.dac, path.pin);
    sendAudioInfoFrame(codec->address, path.pin, displayPort);
}

// AMD HDMI codecs place the channels themselves: only the first channel pair is on, the speaker
// allocation is front left / right, and channels 0 and 1 go to slots 0 and 1.
void IOAudioHDAController::setupAMDChannels(uint32_t codecAddress, uint32_t dac, uint32_t pin) {
    // Codecs of revision 3 and later: the converter ramps the PCM volume up (rate 180).
    uint32_t revision = 0;
    getParameter(codecAddress, 0, hda::kParamRevisionID, &revision);
    if ((revision & 0xFF00) >= 0x0300) sendVerb(codecAddress, dac, hda::kVerbATISetRampRate, 180, nullptr);
    const uint32_t pairs[4] = { hda::kVerbATISetMultichannel01, hda::kVerbATISetMultichannel23,
                                hda::kVerbATISetMultichannel45, hda::kVerbATISetMultichannel67 };
    for (uint32_t k = 0; k < 4; k++) {
        uint32_t first = k * 2;                     // first channel of the pair
        sendVerb(codecAddress, pin, pairs[k], (first << 4) | (k == 0 ? 1u : 0u), nullptr);
    }
    sendVerb(codecAddress, pin, hda::kVerbATISetChannelAllocation, 0, nullptr);
    for (uint32_t channel = 0; channel < 8; channel++) {
        uint32_t slot = channel < 2 ? channel : 0xF;     // 0xF: slot not used
        sendVerb(codecAddress, pin, hda::kVerbSetHDMIChanSlot, (slot << 4) | channel, nullptr);
    }
}

// Audio InfoFrame, two channels (HDMI), or the same as a DisplayPort SDP (no checksum).
void IOAudioHDAController::sendAudioInfoFrame(uint32_t codecAddress, uint32_t pin, bool displayPort) {
    uint8_t frame[9] = { 0x84, 0x01, 0x0A, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00 };   // header, checksum, CC = 2 ch
    uint32_t length = sizeof(frame);
    if (displayPort) {
        const uint8_t sdp[8] = { 0x84, 0x1B, 0x44, 0x01, 0x00, 0x00, 0x00, 0x00 };
        memcpy(frame, sdp, sizeof(sdp));
        length = sizeof(sdp);
    } else {
        uint32_t sum = 0;
        for (uint32_t i = 0; i < sizeof(frame); i++) sum += frame[i];
        frame[3] = static_cast<uint8_t>(0x100u - (sum & 0xFFu));
    }
    sendVerb(codecAddress, pin, hda::kVerbSetHDMIDipIndex, 0, nullptr);
    sendVerb(codecAddress, pin, hda::kVerbSetHDMIDipXmit, hda::kDipXmitDisable, nullptr);
    sendVerb(codecAddress, pin, hda::kVerbSetHDMIDipIndex, 0, nullptr);
    for (uint32_t i = 0; i < length; i++) sendVerb(codecAddress, pin, hda::kVerbSetHDMIDipData, frame[i], nullptr);
    sendVerb(codecAddress, pin, hda::kVerbSetHDMIDipIndex, 0, nullptr);
    sendVerb(codecAddress, pin, hda::kVerbSetHDMIDipXmit, hda::kDipXmitBest, nullptr);
}

// A framebuffer of the graphics that feeds this controller's HDMI codec: the Intel graphics for an
// Intel controller, or the graphics card this controller is part of (both behind the same PCI bridge).
bool IOAudioHDAController::sameGraphics(IOService *framebuffer) const {
    IOService *provider = framebuffer;
    IOPCIDevice *gpu = nullptr;
    for (int depth = 0; depth < 10 && provider && !gpu; depth++) {
        gpu = OSDynamicCast(IOPCIDevice, provider);
        provider = provider->getProvider();
    }
    if (!gpu || !pciDevice) return false;
    uint16_t vendor = gpu->configRead16(kIOPCIConfigVendorID);
    if (pciVendor == 0x8086) return vendor == 0x8086;
    return vendor == pciVendor && gpu->getProvider() == pciDevice->getProvider();
}

bool IOAudioHDAController::pinIsDisplayPort(uint32_t codecAddress, uint32_t pin) const {
    return codecAddress < 16 && pin < 32 && (displayPortPins[codecAddress] & (1u << pin));
}

// HDMI / DisplayPort output paths: the output's own path and the pins that follow it.
const hda::OutputPath *IOAudioHDAController::hdmiPathForPin(uint32_t codecAddress, uint32_t pin) const {
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (outputPathValid[i] && outputKind[i] == hda::kKindHDMI &&
            outputPaths[i].codec == codecAddress && outputPaths[i].pin == pin) return &outputPaths[i];
    }
    for (int k = 0; k < numMirrors; k++) {
        if (mirrorPaths[k].codec == codecAddress && mirrorPaths[k].pin == pin) return &mirrorPaths[k];
    }
    return nullptr;
}

// Watched once a second while an Intel HDMI output exists: the framebuffers change when a
// display is plugged in, unplugged, or moved to another pipe.
void IOAudioHDAController::startDisplayWatch() {
    bool intelHDMI = false;
    for (int i = 0; i < hda::kMaxOutputs && !intelHDMI; i++) {
        if (!outputPathValid[i] || outputKind[i] != hda::kKindHDMI) continue;
        const hda::Codec *codec = findCodec(outputPaths[i].codec);
        intelHDMI = codec && ((codec->vendorID >> 16) == 0x8086 || (codec->vendorID >> 16) == 0x1002);
    }
    if (!intelHDMI) return;
    displayTimer = IOTimerEventSource::timerEventSource(this, displayTimerFired);
    if (!displayTimer || getWorkLoop()->addEventSource(displayTimer) != kIOReturnSuccess) {
        LOG("cannot create the display timer");
        OSSafeReleaseNULL(displayTimer);
        return;
    }
    displaySignature = 0;
    routeDisplayAudio();
    displayTimer->setTimeoutMS(1000);
}

void IOAudioHDAController::displayTimerFired(OSObject *owner, IOTimerEventSource *sender) {
    IOAudioHDAController *self = OSDynamicCast(IOAudioHDAController, owner);
    if (!self) return;
    self->routeDisplayAudio();
    sender->setTimeoutMS(1000);
}

// An AMD framebuffer publishes audio-codec-info for every connector, display or not (the WX 4100
// has six of them, one display). A connector has a display when its signal type is set or
// the framebuffer drives pixels.
bool IOAudioHDAController::amdFramebufferHasDisplay(IOService *framebuffer) const {
    const char *keys[2] = { kIOFBAVSignalTypeKey, "IOFBCurrentPixelCount" };
    for (int k = 0; k < 2; k++) {
        OSObject *value = framebuffer->getProperty(keys[k]);
        if (OSNumber *number = OSDynamicCast(OSNumber, value)) {
            if (number->unsigned64BitValue()) return true;
        } else if (OSData *data = OSDynamicCast(OSData, value)) {
            const uint8_t *bytes = static_cast<const uint8_t *>(data->getBytesNoCopy());
            for (unsigned i = 0; i < data->getLength(); i++) if (bytes[i]) return true;
        }
    }
    return false;
}

// Asks the AMD framebuffer of a display to turn its audio on (attribute kConnectionEnableAudio),
// under the framebuffer's own gate. Called once when the display appears, not on every watch.
static IOReturn amdFramebufferAudioAction(OSObject *target, void *, void *, void *, void *) {
    IOFramebuffer *framebuffer = static_cast<IOFramebuffer *>(target);
    return framebuffer->setAttributeForConnection(0, kConnectionEnableAudio, 1);
}

void IOAudioHDAController::enableAMDFramebufferAudio(IOService *framebuffer) {
    if (!framebuffer->metaCast("IOFramebuffer")) return;
    IOWorkLoop *loop = framebuffer->getWorkLoop();
    if (!loop) return;
    IOReturn result = loop->runAction(amdFramebufferAudioAction, framebuffer);
    LOG("AMD framebuffer audio: 0x%x", result);
}

// Each framebuffer with a display that takes audio publishes audio-codec-info: byte 0 codec,
// byte 1 display pipe, byte 2 the codec pin of its connector (Intel: 5, 6, 7 for ports B, C, D).
// That pin is pointed at the display: its converter, the InfoFrame, its output. When the firmware
// left DP 1.2 on, the pin has one device per pipe, and the display's pipe is selected first.
// Published as IOAudioHDADisplayAudio.
// The name of a display, from its EDID: the "monitor name" descriptor (tag 0xFC) of the base block.
static bool edidMonitorName(const uint8_t *edid, uint32_t length, char *out, size_t size) {
    if (length < 128 || size < 14) return false;
    static const uint8_t header[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (memcmp(edid, header, sizeof(header)) != 0) return false;
    for (uint32_t offset = 54; offset <= 108; offset += 18) {
        const uint8_t *d = edid + offset;
        if (d[0] || d[1] || d[2] || d[3] != 0xFC) continue;
        size_t n = 0;
        for (uint32_t i = 5; i < 18; i++) {
            if (d[i] == 0x0A) break;
            if (d[i] < 0x20 || d[i] > 0x7E) break;
            out[n++] = static_cast<char>(d[i]);
        }
        while (n && out[n - 1] == ' ') n--;
        out[n] = 0;
        return n > 0;
    }
    return false;
}

// Radeon only. The names of the displays on this graphics card, joined with " + ". The EDID is
// published by the display objects under the framebuffer. `displaysSeen` counts the displays
// found, with or without a name.
int IOAudioHDAController::findMonitorNames(char *out, size_t size, int *displaysSeen) {
    out[0] = 0;
    *displaysSeen = 0;
    int named = 0;
    OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
    if (!match) return 0;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return 0;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *framebuffer = OSDynamicCast(IOService, object);
        if (!framebuffer || !sameGraphics(framebuffer)) continue;
        OSData *info = OSDynamicCast(OSData, framebuffer->getProperty("audio-codec-info"));
        if (!info || info->getLength() < 3) continue;
        const uint8_t *bytes = static_cast<const uint8_t *>(info->getBytesNoCopy());
        if (!bytes[0] && !bytes[1] && !bytes[2]) continue;
        if (!amdFramebufferHasDisplay(framebuffer)) continue;
        (*displaysSeen)++;
        OSObject *property = framebuffer->copyProperty("IODisplayEDID", gIOServicePlane, kIORegistryIterateRecursively);
        OSData *edid = OSDynamicCast(OSData, property);
        char name[hda::kNameSize] = "";
        if (edid && edidMonitorName(static_cast<const uint8_t *>(edid->getBytesNoCopy()), edid->getLength(), name, sizeof(name))) {
            if (named) strlcat(out, " + ", size);
            strlcat(out, name, size);
            named++;
        }
        if (property) property->release();
    }
    iterator->release();
    return named;
}

// Radeon only. One entry per display on this graphics card: the codec pin of its connector (the
// framebuffer's audio-codec-info, as routeDisplayAudio reads it), DisplayPort or HDMI, and the
// display's own name from its EDID. Returns the number of displays found.
int IOAudioHDAController::findRadeonDisplays(hda::DigitalSink *out, int max) {
    int count = 0;
    OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
    if (!match) return 0;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return 0;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *framebuffer = OSDynamicCast(IOService, object);
        if (!framebuffer || !sameGraphics(framebuffer) || count >= max) continue;
        OSData *info = OSDynamicCast(OSData, framebuffer->getProperty("audio-codec-info"));
        if (!info || info->getLength() < 3) continue;
        const uint8_t *bytes = static_cast<const uint8_t *>(info->getBytesNoCopy());
        if (!bytes[0] && !bytes[1] && !bytes[2]) continue;
        if (!amdFramebufferHasDisplay(framebuffer)) continue;

        // The codec that has this pin: the one the framebuffer names, else the first AMD codec with it.
        const hda::Codec *codec = findCodec(bytes[0]);
        if (!codec || (codec->vendorID >> 16) != 0x1002 || !findWidget(codec, bytes[2])) {
            codec = nullptr;
            for (uint32_t c = 0; c < numCodecs && !codec; c++) {
                if ((codecs[c]->vendorID >> 16) == 0x1002 && findWidget(codecs[c], bytes[2])) codec = codecs[c];
            }
        }
        const hda::Widget *pin = codec ? findWidget(codec, bytes[2]) : nullptr;
        if (!pin || !hda::isOutputPin(pin)) continue;
        bool duplicate = false;
        for (int i = 0; i < count && !duplicate; i++) duplicate = out[i].codec == codec->address && out[i].pin == pin->node;
        if (duplicate) continue;

        uint32_t connector = 0;
        OSData *type = OSDynamicCast(OSData, framebuffer->getProperty("connector-type"));
        if (type && type->getLength() >= 4) memcpy(&connector, type->getBytesNoCopy(), sizeof(connector));
        hda::DigitalSink &sink = out[count];
        sink.codec = static_cast<uint8_t>(codec->address);
        sink.pin = pin->node;
        sink.displayPort = connector == 0x400;
        sink.name[0] = 0;
        OSObject *property = framebuffer->copyProperty("IODisplayEDID", gIOServicePlane, kIORegistryIterateRecursively);
        OSData *edid = OSDynamicCast(OSData, property);
        if (!edid || !edidMonitorName(static_cast<const uint8_t *>(edid->getBytesNoCopy()), edid->getLength(),
                                      sink.name, sizeof(sink.name))) {
            sink.name[0] = 0;
        }
        if (property) property->release();
        if (!sink.name[0]) strlcpy(sink.name, sink.displayPort ? "DisplayPort" : "HDMI", sizeof(sink.name));
        count++;
    }
    iterator->release();
    return count;
}

// A Radeon display is named after its EDID once it is known: the HDMI output takes the name
// of the monitor, in Sound settings and in Audio MIDI Setup.
void IOAudioHDAController::refreshMonitorName() {
    if (pciVendor != 0x1002) return;
    int hdmiOutputs = 0;
    for (int i = 0; i < hda::kMaxOutputs; i++) if (outputPathValid[i] && outputKind[i] == hda::kKindHDMI) hdmiOutputs++;
    if (hdmiOutputs > 1) return;   // one output per display: each already has its own name
    char name[hda::kNameSize] = "";
    int seen = 0;
    int named = findMonitorNames(name, sizeof(name), &seen);
    if (!seen) return;
    if (!named) {
        if (!monitorMissing) {
            monitorMissing = true;
            setProperty("IOAudioHDAMonitorName", "not found: the display has no IODisplayEDID under its framebuffer");
        }
        return;
    }
    monitorMissing = false;
    if (strncmp(name, monitorName, sizeof(monitorName)) == 0) return;
    strlcpy(monitorName, name, sizeof(monitorName));
    setProperty("IOAudioHDAMonitorName", monitorName);
    for (int i = 0; i < hda::kMaxOutputs; i++) {
        if (!outputPathValid[i] || outputKind[i] != hda::kKindHDMI) continue;
        strlcpy(outputNames[i], monitorName, sizeof(outputNames[i]));
        IOAudioHDAEngine *target = splitOutputs ? groupEngine[i] : engine;
        if (target) target->setDescription(splitOutputs ? outputName(i) : outputDeviceName(i));
        if (target && splitOutputs) target->renameDataSource();
    }
    LOG("monitor name %s", monitorName);
}

void IOAudioHDAController::routeDisplayAudio() {
    refreshMonitorName();
    struct Display { uint8_t codec, pipe, port; bool displayPort; IOService *framebuffer; };
    Display displays[4] {};
    int count = 0;
    uint32_t signature = 0x811C9DC5u;

    OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
    if (!match) return;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *framebuffer = OSDynamicCast(IOService, object);
        if (!framebuffer || !sameGraphics(framebuffer)) continue;
        OSData *info = OSDynamicCast(OSData, framebuffer->getProperty("audio-codec-info"));
        if (!info || info->getLength() < 3) continue;
        const uint8_t *bytes = static_cast<const uint8_t *>(info->getBytesNoCopy());
        if (!bytes[0] && !bytes[1] && !bytes[2]) continue;
        if (pciVendor == 0x1002 && !amdFramebufferHasDisplay(framebuffer)) continue;
        uint32_t connector = 0;
        OSData *type = OSDynamicCast(OSData, framebuffer->getProperty("connector-type"));
        if (type && type->getLength() >= 4) memcpy(&connector, type->getBytesNoCopy(), sizeof(connector));
        if (count >= 4) continue;
        Display &d = displays[count++];
        d.codec = bytes[0];
        d.pipe = bytes[1];
        d.port = bytes[2];
        d.displayPort = connector == 0x400;
        d.framebuffer = framebuffer;
        framebuffer->retain();
        uint32_t key = d.codec | (static_cast<uint32_t>(d.pipe) << 8) | (static_cast<uint32_t>(d.port) << 16) |
                       (d.displayPort ? 1u << 24 : 0u);
        signature = (signature ^ key) * 0x01000193u;
    }
    iterator->release();
    struct Release {
        Display *list; int &n;
        ~Release() { for (int i = 0; i < n; i++) if (list[i].framebuffer) list[i].framebuffer->release(); }
    } releaseDisplays { displays, count };
    if (signature == displaySignature) return;
    displaySignature = signature;
    for (uint32_t c = 0; c < 16; c++) displayPortPins[c] = 0;

    char summary[512] = "";
    for (int i = 0; i < count; i++) {
        const Display &d = displays[i];
        char item[192];
        // The codec the framebuffer names, otherwise the Intel codec with HDMI pins.
        if (pciVendor == 0x1002) enableAMDFramebufferAudio(d.framebuffer);
        const hda::Codec *codec = findCodec(d.codec);
        uint32_t maker = codec ? codec->vendorID >> 16 : 0;
        if (maker != 0x8086 && maker != 0x1002) {
            codec = nullptr;
            for (uint32_t c = 0; c < numCodecs && !codec; c++) {
                uint32_t m = codecs[c]->vendorID >> 16;
                if ((m == 0x8086 || m == 0x1002) && findWidget(codecs[c], d.port)) codec = codecs[c];
            }
        }
        const hda::Widget *pin = codec ? findWidget(codec, d.port) : nullptr;
        if (pin && d.displayPort && codec->address < 16 && pin->node < 32) {
            displayPortPins[codec->address] |= 1u << pin->node;
        }
        const hda::OutputPath *path = pin ? hdmiPathForPin(codec->address, pin->node) : nullptr;
        // A pin without an output of its own (not declared as a jack) plays the HDMI output's
        // converter of the same codec.
        hda::OutputPath borrowed {};
        if (pin && hda::isOutputPin(pin) && !path) {
            for (int o = 0; o < hda::kMaxOutputs && !path; o++) {
                if (!outputPathValid[o] || outputKind[o] != hda::kKindHDMI || outputPaths[o].codec != codec->address) continue;
                for (uint32_t k = 0; k < pin->numConnections && k < hda::kMaxConnections; k++) {
                    if (pin->connections[k] != outputPaths[o].dac) continue;
                    borrowed.codec = codec->address;
                    borrowed.dac = outputPaths[o].dac;
                    borrowed.pin = pin->node;
                    borrowed.pinConnection = static_cast<uint8_t>(k);
                    path = &borrowed;
                    break;
                }
            }
        }
        if (!pin || !hda::isOutputPin(pin) || !path) {
            snprintf(item, sizeof(item), "%sport %u pipe %u (%s): no HDMI output on pin 0x%02x", summary[0] ? "; " : "",
                     d.port, d.pipe, d.displayPort ? "DisplayPort" : "HDMI", d.port);
            strlcat(summary, item, sizeof(summary));
            continue;
        }

        uint32_t list = 0;
        getParameter(codec->address, pin->node, hda::kParamDeviceListLength, &list);
        uint32_t devices = (list & 0x3F) + 1;
        uint32_t selected = 0;
        if (devices > 1 && d.pipe < devices) {
            sendVerb(codec->address, pin->node, hda::kVerbSetDeviceSelect, d.pipe, nullptr);
        }
        sendVerb(codec->address, pin->node, hda::kVerbGetDeviceSelect, 0, &selected);

        // The pin for this display: its converter, the InfoFrame, then its output.
        setPowerD0(codec, pin);
        if (pin->numConnections > 1) {
            sendVerb(codec->address, pin->node, hda::kVerbSetConnectSelect, path->pinConnection, nullptr);
        }
        setupHDMIPath(*path, d.displayPort);
        enableDigitalPin(codec, pin);

        uint32_t sense = 0;
        sendVerb(codec->address, pin->node, hda::kVerbGetPinSense, 0, &sense);
        hda::DigitalSink sink {};
        bool eld = (sense & hda::kPinSenseELDValid) && readELD(codec->address, pin->node, &sink);
        // AMD codecs have no standard ELD: a display is there when the speaker allocation is set.
        uint32_t speakers = 0;
        bool amd = (codec->vendorID >> 16) == 0x1002;
        if (amd) sendVerb(codec->address, pin->node, hda::kVerbATIGetSpeakerAlloc, 0, &speakers);
        char amdText[40] = "";
        if (amd) snprintf(amdText, sizeof(amdText), ", speakers 0x%08x", speakers);
        snprintf(item, sizeof(item),
                 "%sport %u pipe %u (%s): codec %u pin 0x%02x DAC 0x%02x, %u device%s, device 0x%02x, sense 0x%08x%s%s%s",
                 summary[0] ? "; " : "", d.port, d.pipe, d.displayPort ? "DisplayPort" : "HDMI", codec->address,
                 pin->node, path->dac, devices, devices > 1 ? "s" : "", selected & 0x3F, sense,
                 amdText, eld ? ", ELD " : "", eld ? sink.name : "");
        strlcat(summary, item, sizeof(summary));
    }
    if (!count) strlcpy(summary, "no display with audio", sizeof(summary));
    setProperty("IOAudioHDADisplayAudio", summary);
    LOG("IOAudioHDADisplayAudio %s", summary);
}

// The pin output and its amp, turned on last, once the pin is set up.
void IOAudioHDAController::enableDigitalPin(const hda::Codec *codec, const hda::Widget *pin) {
    sendVerb(codec->address, pin->node, hda::kVerbSetPinControl, hda::kPinControlOut, nullptr);
    unmuteOutputAmp(codec, pin);
}

// Before each stream on an HDMI output. The graphics driver can reset the display codec after
// our setup (when it brings a display up): widgets back in D3, pin outputs off, amps muted, and on
// Intel the extra pins hidden again. So every pin of the output is set up again before it plays.
void IOAudioHDAController::prepareHDMIStream(int group) {
    const hda::OutputPath *paths[1 + hda::kMaxSinks] {};
    int count = 0;
    paths[count++] = &outputPaths[group];
    if (group == mirrorGroup) for (int k = 0; k < numMirrors; k++) paths[count++] = &mirrorPaths[k];
    for (int i = 0; i < count; i++) {
        const hda::OutputPath &path = *paths[i];
        const hda::Codec *codec = findCodec(path.codec);
        const hda::Widget *pin = codec ? findWidget(codec, path.pin) : nullptr;
        if (!pin) continue;
        uint32_t vendorNode = intelVendorNode(codec->vendorID);
        uint32_t before = 0, after = 0;
        if (vendorNode && showIntelDisplayPins(codec->address, vendorNode, &before, &after) && before != after) {
            LOG("HDMI: Intel display codec was reset, pins shown again (0x%08x -> 0x%08x)", before, after);
        }
        bool displayPort = (i == 0 && outputDP[group]) || pinIsDisplayPort(path.codec, path.pin);
        configurePath(path, hda::kFormat48k16Stereo, false, true);
        setupHDMIPath(path, displayPort);
        enableDigitalPin(codec, pin);
    }
}

// MARK: - Intel graphics before the controller reset

// True while the reset has to wait. Intel HDA controllers on machines with Intel graphics wait
// for an AppleIntelFramebuffer, then 2 s more; without one after 30 s, they start anyway.
// Published as IOAudioHDAGraphicsWait.
bool IOAudioHDAController::waitForIntelGraphics() {
    if (graphicsWaitDone) return false;
    // pciVendor is only set by startHardware(), which runs after this wait: read it here.
    if (!pciDevice || pciDevice->configRead16(kIOPCIConfigVendorID) != 0x8086) {
        graphicsWaitDone = true;
        return false;
    }
    if (!graphicsWaitStart && !hasIntelGraphics()) {
        graphicsWaitDone = true;
        setProperty("IOAudioHDAGraphicsWait", "no Intel graphics found, no wait");
        return false;
    }
    if (!graphicsWaitStart) graphicsWaitStart = familyWaitTicks;
    if (!framebufferTick && hasIntelFramebuffer()) framebufferTick = familyWaitTicks;
    uint32_t waited = familyWaitTicks - graphicsWaitStart;
    bool ready = framebufferTick && familyWaitTicks >= framebufferTick + 2;
    // Skylake to Comet Lake graphics: the display codec (HDMI / DP) answers the controller reset
    // only while the graphics power well 2 is on, and the graphics driver turns that on once the
    // display is lit. The display publishes audio-codec-info some seconds after its framebuffer
    // (10 s at most), then the reset waits for the power well (20 s in all, from the framebuffer).
    if (ready) {
        int power = displayPowerState();           // -1 not Gen9 or no answer, 0 off, 1 on
        if (power >= 0) {
            bool display = hasDisplayWithAudio();
            bool external = display || hasExternalIntelDisplay();
            uint32_t since = familyWaitTicks - framebufferTick;
            if (!display && external && since < 10) return true;
            if (display && power == 0 && since < 20) return true;
            char note[96];
            if (!external)       snprintf(note, sizeof(note), "no external display after %u s, started immediately", since);
            else if (!display)   snprintf(note, sizeof(note), "no display with audio after %u s, started anyway", since);
            else if (power == 0) snprintf(note, sizeof(note), "power well 2 still off after %u s, started anyway", since);
            else                 snprintf(note, sizeof(note), "display with audio, power well 2 on after %u s", since);
            setProperty("IOAudioHDADisplayPowerWait", note);
            LOG("display power wait: %s", note);
        }
    }
    // Found: 2 s more for its displays. Not found after 30 s: the Intel graphics have no display
    // (screens on another graphics card). Some framebuffers come up late (10 s on a NUC5 with
    // Clover), so the wait is not cut shorter.
    if (!ready && (framebufferTick ? true : waited < 30)) return true;
    graphicsWaitDone = true;
    char text[96];
    if (ready) snprintf(text, sizeof(text), "Intel framebuffer after %u s, reset %u s later", framebufferTick - graphicsWaitStart, familyWaitTicks - framebufferTick);
    else       snprintf(text, sizeof(text), "no Intel framebuffer after %u s", waited);
    setProperty("IOAudioHDAGraphicsWait", text);
    LOG("graphics wait: %s", text);
    return false;
}

// Radeon: the displays of this graphics card that are lit and take audio. Read before the
// controller is started (pciVendor is not set yet), so the card is told by its PCI parent.
uint32_t IOAudioHDAController::radeonDisplayCount() {
    uint32_t count = 0;
    OSDictionary *match = IOService::serviceMatching("IOFramebuffer");
    if (!match) return 0;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return 0;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *framebuffer = OSDynamicCast(IOService, object);
        if (!framebuffer) continue;
        IOService *provider = framebuffer;
        IOPCIDevice *gpu = nullptr;
        for (int depth = 0; depth < 10 && provider && !gpu; depth++) {
            gpu = OSDynamicCast(IOPCIDevice, provider);
            provider = provider->getProvider();
        }
        if (!gpu || gpu->configRead16(kIOPCIConfigVendorID) != 0x1002 || gpu->getProvider() != pciDevice->getProvider()) continue;
        OSData *info = OSDynamicCast(OSData, framebuffer->getProperty("audio-codec-info"));
        if (!info || info->getLength() < 3) continue;
        const uint8_t *bytes = static_cast<const uint8_t *>(info->getBytesNoCopy());
        if (!bytes[0] && !bytes[1] && !bytes[2]) continue;
        if (amdFramebufferHasDisplay(framebuffer)) count++;
    }
    iterator->release();
    return count;
}

// True while the start waits. A Radeon controller waits until at least one display is lit and
// the number of displays has not changed for 3 s, or 12 s in all. Published as
// IOAudioHDARadeonWait. Other controllers do not wait.
bool IOAudioHDAController::waitForRadeonDisplays() {
    if (radeonWaitDone) return false;
    if (!pciDevice || pciDevice->configRead16(kIOPCIConfigVendorID) != 0x1002) {
        radeonWaitDone = true;
        return false;
    }
    if (!radeonWaitStart) {
        radeonWaitStart = familyWaitTicks;
        radeonChangeTick = familyWaitTicks;
    }
    uint32_t lit = radeonDisplayCount();
    if (lit != radeonLit) {
        radeonLit = lit;
        radeonChangeTick = familyWaitTicks;
    }
    uint32_t waited = familyWaitTicks - radeonWaitStart;
    bool settled = radeonLit && familyWaitTicks >= radeonChangeTick + 3;
    if (!settled && waited < 12) return true;
    radeonWaitDone = true;
    char text[96];
    snprintf(text, sizeof(text), "%u display%s lit after %u s%s", radeonLit, radeonLit == 1 ? "" : "s", waited,
             settled ? "" : " (gave up waiting)");
    setProperty("IOAudioHDARadeonWait", text);
    LOG("Radeon wait: %s", text);
    return false;
}

// The Intel display controller (PCI class 0x03, vendor 0x8086), retained; null if none.
IOPCIDevice *IOAudioHDAController::findIntelGraphics() {
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return nullptr;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return nullptr;
    IOPCIDevice *found = nullptr;
    while (OSObject *object = iterator->getNextObject()) {
        IOPCIDevice *device = OSDynamicCast(IOPCIDevice, object);
        if (!device) continue;
        if (device->configRead16(kIOPCIConfigVendorID) == 0x8086 &&
            device->configRead8(kIOPCIConfigClassCode + 2) == 0x03) {
            found = device;
            found->retain();
            break;
        }
    }
    iterator->release();
    return found;
}

// An Intel framebuffer whose display takes audio (it publishes audio-codec-info).
bool IOAudioHDAController::hasDisplayWithAudio() {
    OSDictionary *match = IOService::serviceMatching("AppleIntelFramebuffer");
    if (!match) return false;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return false;
    bool found = false;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *framebuffer = OSDynamicCast(IOService, object);
        OSData *info = framebuffer ? OSDynamicCast(OSData, framebuffer->getProperty("audio-codec-info")) : nullptr;
        if (!info || info->getLength() < 3) continue;
        const uint8_t *bytes = static_cast<const uint8_t *>(info->getBytesNoCopy());
        if (bytes[0] || bytes[1] || bytes[2]) {
            found = true;
            break;
        }
    }
    iterator->release();
    return found;
}

// True if any non-internal (non-eDP/LVDS) Intel framebuffer has an active display pipe.
// Avoids a 10 s cold-boot stall on laptops when only the internal eDP panel is attached.
bool IOAudioHDAController::hasExternalIntelDisplay() {
    OSDictionary *match = IOService::serviceMatching("AppleIntelFramebuffer");
    if (!match) return true;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return true;
    bool sawAny = false;
    bool found = false;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *framebuffer = OSDynamicCast(IOService, object);
        if (!framebuffer) continue;
        sawAny = true;
        OSData *conn = OSDynamicCast(OSData, framebuffer->getProperty("connector-type"));
        if (conn && conn->getLength() >= 4) {
            const uint8_t *c = static_cast<const uint8_t *>(conn->getBytesNoCopy());
            uint32_t ctype = static_cast<uint32_t>(c[0]) | (static_cast<uint32_t>(c[1]) << 8) |
                             (static_cast<uint32_t>(c[2]) << 16) | (static_cast<uint32_t>(c[3]) << 24);
            if (ctype == 0x00000002u) continue;    // internal LVDS/eDP panel never carries HDMI/DP audio
        }
        OSData *pipe = OSDynamicCast(OSData, framebuffer->getProperty("AAPL,DisplayPipe"));
        if (!pipe || pipe->getLength() < 2) {
            found = true;                          // conservative fallback if property is absent
            break;
        }
        const uint8_t *p = static_cast<const uint8_t *>(pipe->getBytesNoCopy());
        uint16_t pipeId = static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(p[1] << 8);
        if (pipeId != 0xFFFFu) {
            found = true;
            break;
        }
    }
    iterator->release();
    return sawAny ? found : true;
}

// Power well 2 of Skylake to Comet Lake (Gen9) graphics, read only. The four request registers
// (BIOS, driver, KVMR, debug) at 0x45400 each carry its request (bit 31) and state (bit 30). Returns 1 on, 0 off,
// -1 when the graphics are not Gen9 or the registers do not answer.
int IOAudioHDAController::displayPowerState() {
    constexpr uint32_t kPowerWells = 0x45400;
    IOPCIDevice *gpu = findIntelGraphics();
    if (!gpu) return -1;
    // Gen9 device IDs: Skylake 19xx, Kaby Lake 59xx and 87xx, Coffee Lake 3Exx, Comet Lake 9Bxx.
    uint16_t family = static_cast<uint16_t>(gpu->configRead16(kIOPCIConfigDeviceID) >> 8);
    if (family != 0x19 && family != 0x59 && family != 0x87 && family != 0x3E && family != 0x9B) {
        gpu->release();
        return -1;
    }
    IOMemoryMap *map = gpu->mapDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0);
    gpu->release();
    if (!map) return -1;
    int state = -1;
    if (map->getLength() >= kPowerWells + 16) {
        uint32_t all = 0, first = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < 4; i++) {
            uint32_t value = *reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress() + kPowerWells + 4 * i);
            if (!i) first = value;
            all |= value;
        }
        if (first != 0xFFFFFFFFu) state = (all & (3u << 30)) ? 1 : 0;   // requested (31) or on (30): in use either way
    }
    map->release();
    return state;
}

// An Intel display controller (PCI class 0x03, vendor 0x8086) on the machine.
bool IOAudioHDAController::hasIntelGraphics() {
    OSDictionary *match = IOService::serviceMatching("IOPCIDevice");
    if (!match) return false;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return false;
    bool found = false;
    while (OSObject *object = iterator->getNextObject()) {
        IOService *device = OSDynamicCast(IOService, object);
        if (!device) continue;
        OSData *vendor = OSDynamicCast(OSData, device->getProperty("vendor-id"));
        OSData *classCode = OSDynamicCast(OSData, device->getProperty("class-code"));
        if (!vendor || !classCode || vendor->getLength() < 2 || classCode->getLength() < 3) continue;
        const uint8_t *v = static_cast<const uint8_t *>(vendor->getBytesNoCopy());
        const uint8_t *c = static_cast<const uint8_t *>(classCode->getBytesNoCopy());
        if (v[0] == 0x86 && v[1] == 0x80 && c[2] == 0x03) {
            found = true;
            break;
        }
    }
    iterator->release();
    return found;
}

bool IOAudioHDAController::hasIntelFramebuffer() {
    OSDictionary *match = IOService::serviceMatching("AppleIntelFramebuffer");
    if (!match) return false;
    OSIterator *iterator = IOService::getMatchingServices(match);
    match->release();
    if (!iterator) return false;
    bool found = iterator->getNextObject() != nullptr;
    iterator->release();
    return found;
}
