//
//  HDAOutputPlan.hpp
//  IOAudioHDA
//
//  Codec widget graph and output planning: which output jacks get an audio
//  device, which converter (DAC) and mixer each one uses, and their names.
//  Plain C++ with no kernel dependency, so the same code can be checked
//  against codec dumps from testers.
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#ifndef IOAudioHDA_HDAOutputPlan_hpp
#define IOAudioHDA_HDAOutputPlan_hpp

#include "HDARegisters.hpp"
#include "HDAStrings.hpp"

namespace hda {

constexpr uint32_t kMaxCodecs      = 4;
constexpr uint32_t kMaxWidgets     = 128;
constexpr uint32_t kMaxConnections = 32;

struct Widget {
    uint8_t  node;
    uint8_t  type;
    uint8_t  numConnections;
    uint32_t caps;
    uint32_t pinCaps;
    uint32_t config;
    uint32_t pcmCaps;
    uint8_t  connections[kMaxConnections];
};

struct Codec {
    uint8_t  address;
    uint8_t  audioGroup;      // audio function group node, 0 if none
    uint8_t  firstNode;
    uint8_t  numWidgets;
    uint32_t vendorID;
    uint32_t subsystemID;
    uint32_t pcmCaps;
    Widget   widgets[kMaxWidgets];
};

struct InputPath {
    uint8_t codec;
    uint8_t adc;
    uint8_t via;              // selector or mixer between pin and ADC, 0 if direct
    uint8_t pin;
    uint8_t adcConnection;    // index of the via (or pin) in the ADC connection list
    uint8_t viaConnection;    // index of the pin in the via connection list
};

struct OutputPath {
    uint8_t codec;
    uint8_t dac;
    uint8_t via;              // selector or mixer between DAC and pin, 0 if direct
    uint8_t pin;
    uint8_t pinConnection;    // index of the DAC (or via) in the pin connection list
    uint8_t viaConnection;    // index of the DAC in the via connection list
};

// Outputs: 0 internal speakers, 1 headphones, 2 line out (the main ones, as before), then
// 3 and up: the other output jacks (more line outs, S/PDIF), one audio device each.
constexpr int kOutputSpeaker    = 0;
constexpr int kOutputHeadphones = 1;
constexpr int kOutputLineOut    = 2;
constexpr int kFirstExtraOutput = 3;
constexpr int kMaxOutputs       = 8;
constexpr uint32_t kNameSize    = 96;   // names are UTF-8: room for every language

enum OutputKind : uint8_t { kKindSpeaker, kKindHeadphones, kKindLineOut, kKindDigital, kKindHDMI };

// An HDMI or DisplayPort pin with a display connected (found by the controller at start).
struct DigitalSink {
    uint8_t codec;
    uint8_t pin;
    bool    displayPort;
    char    name[kNameSize];    // monitor name from the ELD, or "HDMI" / "DisplayPort"
};
constexpr int kMaxSinks = 8;

constexpr uint32_t kPinDeviceSPDIFOut = 0x4;

inline uint32_t pinColor(uint32_t config)         { return (config >> 12) & 0xF; }
inline uint32_t pinGrossLocation(uint32_t config) { return (config >> 28) & 0x3; }   // 0 = external, main chassis

inline const Widget *findWidget(const Codec *codec, uint32_t node) {
    for (uint32_t i = 0; i < codec->numWidgets; i++) {
        if (codec->widgets[i].node == node) return &codec->widgets[i];
    }
    return nullptr;
}

inline bool isDAC(const Widget *widget, bool digital) {
    return widget && widget->type == kWidgetAudioOut && ((widget->caps & kWidgetCapsDigital) != 0) == digital;
}

// Node sets (one bit per node number)
struct NodeSet {
    uint32_t bits[8] {};
    bool has(uint32_t node) const { return node && (bits[(node >> 5) & 7] >> (node & 31)) & 1u; }
    void add(uint32_t node) { if (node) bits[(node >> 5) & 7] |= 1u << (node & 31); }
};

// A path from a converter to this pin: directly, or through one selector or mixer. Converters
// in `dacs` and mixers in `vias` are taken by other outputs and skipped (null sets: none).
inline bool findPinPath(const Codec *codec, const Widget *pin, bool digital, OutputPath *path,
                        const NodeSet *dacs = nullptr, const NodeSet *vias = nullptr, uint32_t excludeDAC = 0) {
    for (uint32_t c = 0; c < pin->numConnections; c++) {
        const Widget *target = findWidget(codec, pin->connections[c]);
        if (isDAC(target, digital) && target->node != excludeDAC && !(dacs && dacs->has(target->node))) {
            *path = { codec->address, target->node, 0, pin->node, static_cast<uint8_t>(c), 0 };
            return true;
        }
        if (target && (target->type == kWidgetSelector || target->type == kWidgetMixer) &&
            !(vias && vias->has(target->node))) {
            for (uint32_t v = 0; v < target->numConnections; v++) {
                const Widget *dac = findWidget(codec, target->connections[v]);
                if (isDAC(dac, digital) && dac->node != excludeDAC && !(dacs && dacs->has(dac->node))) {
                    *path = { codec->address, dac->node, target->node, pin->node,
                              static_cast<uint8_t>(c), static_cast<uint8_t>(v) };
                    return true;
                }
            }
        }
    }
    return false;
}

inline bool isOutputPin(const Widget *pin) {
    return pin->type == kWidgetPin && (pin->pinCaps & kPinCapsOutput) &&
           pinConnectivity(pin->config) != kPinConnectivityNone;
}

// First analog path to a pin of this device type (speaker, headphones, line out).
inline bool findOutputPath(const Codec *codec, uint32_t device, OutputPath *path, uint32_t excludeDAC = 0) {
    for (uint32_t i = 0; i < codec->numWidgets; i++) {
        const Widget *pin = &codec->widgets[i];
        if (!isOutputPin(pin) || pinDevice(pin->config) != device) continue;
        if (findPinPath(codec, pin, false, path, nullptr, nullptr, excludeDAC)) return true;
    }
    return false;
}

struct OutputPlan {
    OutputPath path[kMaxOutputs] {};
    bool       valid[kMaxOutputs] {};
    uint8_t    kind[kMaxOutputs] {};
    uint32_t   config[kMaxOutputs] {};
    char       name[kMaxOutputs][kNameSize] {};
    char       sinkName[kMaxOutputs][kNameSize] {};   // HDMI outputs: the display's name
    bool       displayPort[kMaxOutputs] {};
    int        order[kMaxOutputs] {};       // menu order (also the stream descriptor order)
    uint32_t   streamSlot[kMaxOutputs] {};
    int        count {0};                   // valid outputs
    bool       split {false};               // one audio device per output
    bool       headphonesOwnDAC {false};
};

inline void appendText(char *dst, uint32_t size, const char *src) {
    uint32_t n = 0;
    while (n < size && dst[n]) n++;
    while (n + 1 < size && *src) dst[n++] = *src++;
    if (n < size) dst[n] = 0;
}

inline void nameOutputs(OutputPlan *plan, const Words &words) {
    // Line outs: one is "Line Out"; several are told apart by the jack colour the firmware
    // declares, or numbered when colours are missing or repeated.
    int lineOuts[kMaxOutputs];
    int numLineOuts = 0;
    for (int i = 0; i < kMaxOutputs; i++) {
        plan->name[i][0] = 0;
        if (!plan->valid[i]) continue;
        switch (plan->kind[i]) {
            case kKindSpeaker:    appendText(plan->name[i], kNameSize, words.speakers); break;
            case kKindHeadphones: appendText(plan->name[i], kNameSize, words.headphones); break;
            case kKindDigital:    appendText(plan->name[i], kNameSize, words.digitalOut); break;
            case kKindHDMI:       appendText(plan->name[i], kNameSize, plan->sinkName[i]); break;
            default:              appendText(plan->name[i], kNameSize, words.lineOut); lineOuts[numLineOuts++] = i; break;
        }
    }
    if (numLineOuts < 2) return;

    bool byColour = true;
    for (int a = 0; a < numLineOuts && byColour; a++) {
        uint32_t colour = pinColor(plan->config[lineOuts[a]]);
        if (!colourWord(words, colour)) byColour = false;
        for (int b = 0; b < a && byColour; b++) {
            if (pinColor(plan->config[lineOuts[b]]) == colour) byColour = false;
        }
    }
    for (int a = 0; a < numLineOuts; a++) {
        char *name = plan->name[lineOuts[a]];
        if (byColour) {
            appendText(name, kNameSize, " (");
            appendText(name, kNameSize, colourWord(words, pinColor(plan->config[lineOuts[a]])));
            appendText(name, kNameSize, ")");
        } else if (a > 0) {
            char number[4] = { ' ', static_cast<char>('1' + a), 0, 0 };
            appendText(name, kNameSize, number);
        }
    }
}

// Decides the outputs. `outputStreams` is the number of output stream descriptors.
inline void planOutputs(const Codec *const *codecs, uint32_t numCodecs, uint32_t outputStreams, OutputPlan *plan,
                        const Words &words = englishWords(), const DigitalSink *sinks = nullptr, int numSinks = 0) {
    *plan = OutputPlan {};

    // The main outputs, found as before: speakers, headphones, line out.
    static const uint32_t devices[3] = { kPinDeviceSpeaker, kPinDeviceHPOut, kPinDeviceLineOut };
    static const uint8_t kinds[3] = { kKindSpeaker, kKindHeadphones, kKindLineOut };
    for (int i = 0; i < 3; i++) {
        plan->kind[i] = kinds[i];
        for (uint32_t c = 0; c < numCodecs && !plan->valid[i]; c++) {
            plan->valid[i] = findOutputPath(codecs[c], devices[i], &plan->path[i]);
        }
    }
    int baseCount = (plan->valid[0] ? 1 : 0) + (plan->valid[1] ? 1 : 0) + (plan->valid[2] ? 1 : 0);
    if (!baseCount && !numSinks) return;

    // The other output jacks of the codecs already used (never an HDMI codec): more line outs
    // and S/PDIF, on the main chassis only (no dock jacks). Each needs a converter and a mixer
    // of its own, so it never changes what the main outputs play.
    NodeSet usedDACs[kMaxCodecs], usedVias[kMaxCodecs];
    auto mark = [&](const OutputPath &p) {
        for (uint32_t c = 0; c < numCodecs && c < kMaxCodecs; c++) {
            if (codecs[c]->address != p.codec) continue;
            usedDACs[c].add(p.dac);
            usedVias[c].add(p.via);
        }
    };
    if (plan->valid[0]) mark(plan->path[0]);
    if (plan->valid[2]) mark(plan->path[2]);
    int next = kFirstExtraOutput;
    int room = static_cast<int>(outputStreams) - baseCount;   // stream descriptors left
    for (uint32_t c = 0; c < numCodecs && c < kMaxCodecs; c++) {
        const Codec *codec = codecs[c];
        bool driven = false;
        for (int i = 0; i < 3; i++) driven |= plan->valid[i] && plan->path[i].codec == codec->address;
        if (!driven) continue;

        for (uint32_t w = 0; w < codec->numWidgets && next < kMaxOutputs && room > 0; w++) {
            const Widget *pin = &codec->widgets[w];
            if (!isOutputPin(pin)) continue;
            if (pinConnectivity(pin->config) != kPinConnectivityJack) continue;
            if (pinGrossLocation(pin->config) != 0) continue;
            uint32_t device = pinDevice(pin->config);
            if (device != kPinDeviceLineOut && device != kPinDeviceSPDIFOut) continue;
            bool taken = false;
            for (int i = 0; i < next; i++) taken |= plan->valid[i] && plan->path[i].codec == codec->address &&
                                                    plan->path[i].pin == pin->node;
            if (taken) continue;

            bool digital = device == kPinDeviceSPDIFOut;
            OutputPath path {};
            if (!findPinPath(codec, pin, digital, &path, &usedDACs[c], &usedVias[c])) continue;
            plan->path[next] = path;
            plan->valid[next] = true;
            plan->kind[next] = digital ? kKindDigital : kKindLineOut;
            plan->config[next] = pin->config;
            usedDACs[c].add(path.dac);
            usedVias[c].add(path.via);
            next++;
            room--;
        }
    }

    // HDMI / DisplayPort pins with a display connected, on any codec (the HDMI codec of a
    // graphics card has no analog output at all). Each needs a digital converter of its own.
    for (int k = 0; k < numSinks && next < kMaxOutputs && room > 0; k++) {
        for (uint32_t c = 0; c < numCodecs && c < kMaxCodecs; c++) {
            const Codec *codec = codecs[c];
            if (codec->address != sinks[k].codec) continue;
            const Widget *pin = findWidget(codec, sinks[k].pin);
            OutputPath path {};
            if (!pin || !findPinPath(codec, pin, true, &path, &usedDACs[c], &usedVias[c])) break;
            plan->path[next] = path;
            plan->valid[next] = true;
            plan->kind[next] = kKindHDMI;
            plan->config[next] = pin->config;
            plan->displayPort[next] = sinks[k].displayPort;
            plan->sinkName[next][0] = 0;
            appendText(plan->sinkName[next], kNameSize, sinks[k].name);
            usedDACs[c].add(path.dac);
            usedVias[c].add(path.via);
            next++;
            room--;
            break;
        }
    }
    int extras = next - kFirstExtraOutput;

    int total = baseCount + extras;
    bool single = total < 2 && !(baseCount == 0 && total == 1);   // a lone HDMI output still gets its device
    if (single || static_cast<int>(outputStreams) < total) {
        // One device for everything, exactly as before: no extra outputs.
        for (int i = kFirstExtraOutput; i < kMaxOutputs; i++) plan->valid[i] = false;
        plan->count = baseCount;
        for (int i = 0; i < 3; i++) {
            if (!plan->valid[i]) continue;
            const Codec *codec = nullptr;
            for (uint32_t c = 0; c < numCodecs; c++) if (codecs[c]->address == plan->path[i].codec) codec = codecs[c];
            const Widget *pin = codec ? findWidget(codec, plan->path[i].pin) : nullptr;
            plan->config[i] = pin ? pin->config : 0;
        }
        nameOutputs(plan, words);
        return;
    }
    plan->split = true;

    // Headphones get their own converter when the codec has one.
    if (plan->valid[1] && (plan->valid[0] || plan->valid[2])) {
        const Codec *codec = nullptr;
        uint32_t ci = 0;
        for (uint32_t c = 0; c < numCodecs && c < kMaxCodecs; c++) {
            if (codecs[c]->address == plan->path[1].codec) { codec = codecs[c]; ci = c; }
        }
        const Widget *pin = codec ? findWidget(codec, plan->path[1].pin) : nullptr;
        OutputPath own {};
        if (pin && !extras) {
            // No extra output: the same search as before, avoiding the main converter only.
            uint32_t mainDAC = plan->valid[0] ? plan->path[0].dac : plan->path[2].dac;
            if (findOutputPath(codec, kPinDeviceHPOut, &own, mainDAC)) {
                plan->path[1] = own;
                plan->headphonesOwnDAC = true;
            }
        } else if (pin) {
            if (findPinPath(codec, pin, false, &own, &usedDACs[ci], &usedVias[ci])) {
                plan->path[1] = own;
                plan->headphonesOwnDAC = true;
            } else {
                // No free converter: the headphones keep their first path, shared with a main
                // output as before. An extra output on the same converter or mixer is dropped
                // (it would go quiet, or play the headphones' sound).
                const OutputPath &hp = plan->path[1];
                for (int i = kFirstExtraOutput; i < kMaxOutputs; i++) {
                    if (plan->valid[i] && plan->path[i].codec == hp.codec &&
                        (plan->path[i].dac == hp.dac || (hp.via && plan->path[i].via == hp.via))) {
                        plan->valid[i] = false;
                    }
                }
            }
        }
    }

    // Menu order: line out, the other jacks, internal speakers, headphones.
    int n = 0;
    if (plan->valid[2]) plan->order[n++] = 2;
    for (int i = kFirstExtraOutput; i < kMaxOutputs; i++) if (plan->valid[i]) plan->order[n++] = i;
    if (plan->valid[0]) plan->order[n++] = 0;
    if (plan->valid[1]) plan->order[n++] = 1;
    plan->count = n;
    for (int k = 0; k < n; k++) plan->streamSlot[plan->order[k]] = static_cast<uint32_t>(k);

    for (int i = 0; i < 3; i++) {
        if (!plan->valid[i]) continue;
        const Codec *codec = nullptr;
        for (uint32_t c = 0; c < numCodecs; c++) if (codecs[c]->address == plan->path[i].codec) codec = codecs[c];
        const Widget *pin = codec ? findWidget(codec, plan->path[i].pin) : nullptr;
        plan->config[i] = pin ? pin->config : 0;
    }
    nameOutputs(plan, words);
}

// Inputs: group 0 = primary microphone (built-in when present, else jack/line-in),
// group 1 = external / headset microphone on a second independent ADC when available.
constexpr int kInputPrimary  = 0;
constexpr int kInputExternal = 1;
constexpr int kMaxInputs     = 2;

struct InputPlan {
    InputPath path[kMaxInputs] {};
    bool      valid[kMaxInputs] {};
    bool      split {false};
    bool      micSwitch {false};
    InputPath switchJackPath {};
    bool      externalHotplug {false};
    bool      externalFollowsHeadphones {false};
    bool      dellComboQuirk {false};
};

inline bool findPinInputPath(const Codec *codec, const Widget *pin, InputPath *path, uint32_t excludeADC = 0) {
    if (!codec || !pin || pin->type != kWidgetPin || !(pin->pinCaps & kPinCapsInput)) return false;
    for (uint32_t a = 0; a < codec->numWidgets; a++) {
        const Widget *adc = &codec->widgets[a];
        if (adc->type != kWidgetAudioIn || (adc->caps & kWidgetCapsDigital)) continue;
        if (excludeADC && adc->node == excludeADC) continue;
        for (uint32_t c = 0; c < adc->numConnections; c++) {
            if (adc->connections[c] == pin->node) {
                *path = { codec->address, adc->node, 0, pin->node, static_cast<uint8_t>(c), 0 };
                return true;
            }
            const Widget *via = findWidget(codec, adc->connections[c]);
            if (!via || (via->type != kWidgetSelector && via->type != kWidgetMixer)) continue;
            for (uint32_t v = 0; v < via->numConnections; v++) {
                if (via->connections[v] == pin->node) {
                    *path = { codec->address, adc->node, via->node, pin->node,
                              static_cast<uint8_t>(c), static_cast<uint8_t>(v) };
                    return true;
                }
            }
        }
    }
    return false;
}

inline bool findInputPathInCodec(const Codec *codec, int pass, InputPath *path, uint32_t excludeADC = 0) {
    if (!codec) return false;
    for (uint32_t i = 0; i < codec->numWidgets; i++) {
        const Widget *pin = &codec->widgets[i];
        if (pin->type != kWidgetPin || !(pin->pinCaps & kPinCapsInput)) continue;
        uint32_t connectivity = pinConnectivity(pin->config);
        uint32_t device = pinDevice(pin->config);
        if (connectivity == kPinConnectivityNone) continue;
        bool builtIn = connectivity != kPinConnectivityJack;
        if (pass == 0 && !(device == kPinDeviceMicIn && builtIn)) continue;
        if (pass == 1 && !(device == kPinDeviceMicIn && !builtIn)) continue;
        if (pass == 2 && device != kPinDeviceLineIn) continue;
        if (findPinInputPath(codec, pin, path, excludeADC)) return true;
    }
    return false;
}

inline void planInputs(const Codec *const *codecs, uint32_t numCodecs, uint32_t inputStreams,
                       bool hasHeadphoneJack, bool forceComboMic, InputPlan *plan) {
    *plan = InputPlan {};
    if (!inputStreams) return;

    for (int pass = 0; pass < 3 && !plan->valid[kInputPrimary]; pass++) {
        for (uint32_t c = 0; c < numCodecs && !plan->valid[kInputPrimary]; c++) {
            plan->valid[kInputPrimary] = findInputPathInCodec(codecs[c], pass, &plan->path[kInputPrimary]);
        }
    }
    if (!plan->valid[kInputPrimary]) return;

    const Codec *codec = nullptr;
    for (uint32_t c = 0; c < numCodecs; c++) {
        if (codecs[c] && codecs[c]->address == plan->path[kInputPrimary].codec) { codec = codecs[c]; break; }
    }
    if (!codec) return;

    const Widget *primaryPin = findWidget(codec, plan->path[kInputPrimary].pin);
    if (!primaryPin || pinConnectivity(primaryPin->config) == kPinConnectivityJack) return;

    InputPath jack {};
    if (inputStreams >= 2 && findInputPathInCodec(codec, 1, &jack, plan->path[kInputPrimary].adc)) {
        const Widget *jackPin = findWidget(codec, jack.pin);
        plan->path[kInputExternal] = jack;
        plan->valid[kInputExternal] = true;
        plan->split = true;
        bool isAlc295Combo = (codec->vendorID == 0x10ec0295 && jack.pin == 0x19 && hasHeadphoneJack);
        if (isAlc295Combo) {
            plan->externalHotplug = true;
            plan->externalFollowsHeadphones = true;
        } else if (jackPin && (jackPin->pinCaps & kPinCapsPresence)) {
            plan->externalHotplug = true;
        } else if (hasHeadphoneJack) {
            plan->externalHotplug = true;
            plan->externalFollowsHeadphones = true;
        }
        return;
    }

    if (findInputPathInCodec(codec, 1, &jack, 0) &&
        jack.adc == plan->path[kInputPrimary].adc && jack.via == plan->path[kInputPrimary].via) {
        const Widget *adc = findWidget(codec, jack.adc);
        const Widget *via = jack.via ? findWidget(codec, jack.via) : nullptr;
        const Widget *pin = findWidget(codec, jack.pin);
        bool selectorSwitch = via && via->type == kWidgetSelector;
        bool adcSwitch = !jack.via && adc && adc->numConnections > 1;
        if ((selectorSwitch || adcSwitch) && pin && (pin->pinCaps & kPinCapsPresence)) {
            plan->micSwitch = true;
            plan->switchJackPath = jack;
            return;
        }
    }

    bool isDellAlc295 = (codec->vendorID == 0x10ec0295 && (codec->subsystemID >> 16) == 0x1028);
    bool allowComboQuirk = isDellAlc295 || (forceComboMic && (codec->vendorID >> 16) == 0x10ec);
    if (inputStreams >= 2 && hasHeadphoneJack && allowComboQuirk) {
        const Widget *pin19 = findWidget(codec, 0x19);
        if (pin19 && pin19->node != plan->path[kInputPrimary].pin &&
            pin19->type == kWidgetPin &&
            (pin19->pinCaps & kPinCapsInput) && (pin19->pinCaps & kPinCapsVRef80) &&
            pinConnectivity(pin19->config) == kPinConnectivityNone &&
            findPinInputPath(codec, pin19, &jack, plan->path[kInputPrimary].adc)) {
            plan->path[kInputExternal] = jack;
            plan->valid[kInputExternal] = true;
            plan->split = true;
            plan->externalHotplug = true;
            plan->externalFollowsHeadphones = true;
            plan->dellComboQuirk = true;
        }
    }
}

} // namespace hda

#endif
