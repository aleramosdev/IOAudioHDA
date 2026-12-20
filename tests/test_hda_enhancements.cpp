//
//  test_hda_enhancements.cpp
//  IOAudioHDA v1.0.9+ host unit test suite
//

#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../IOAudioHDA/HDARegisters.hpp"
#include "../IOAudioHDA/HDAOutputPlan.hpp"

static int gFailures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        gFailures++; \
    } \
} while (0)

static hda::Widget makeWidget(uint8_t node, uint8_t type, uint32_t caps,
                              uint32_t pinCaps = 0, uint32_t cfg = 0,
                              std::initializer_list<uint8_t> conns = {},
                              uint32_t pcmCaps = 0) {
    hda::Widget w {};
    w.node = node;
    w.type = type;
    w.caps = caps;
    w.pinCaps = pinCaps;
    w.config = cfg;
    w.pcmCaps = pcmCaps;
    for (uint8_t c : conns) {
        if (w.numConnections < hda::kMaxConnections) w.connections[w.numConnections++] = c;
    }
    return w;
}

static hda::Codec makeALC295Codec(uint32_t subsystemID, uint32_t pin19Cfg = 0x411111f0) {
    hda::Codec c {};
    c.address = 0;
    c.audioGroup = 1;
    c.firstNode = 2;
    c.vendorID = 0x10ec0295;
    c.subsystemID = subsystemID;
    c.pcmCaps = hda::kPCMRate44k1 | hda::kPCMRate48k | hda::kPCMRate96k | hda::kPCMRate192k |
                hda::kPCMBit16 | hda::kPCMBit20 | hda::kPCMBit24;

    const hda::Widget list[] = {
        makeWidget(0x02, hda::kWidgetAudioOut, 0x0000041d, 0, 0, {}, c.pcmCaps),
        makeWidget(0x03, hda::kWidgetAudioOut, 0x0000041d, 0, 0, {}, c.pcmCaps),
        makeWidget(0x07, hda::kWidgetAudioIn,  0x0010051b, 0, 0, {0x24}, c.pcmCaps),
        makeWidget(0x08, hda::kWidgetAudioIn,  0x0010051b, 0, 0, {0x23}, c.pcmCaps),
        makeWidget(0x12, hda::kWidgetPin,      0x0040040b, 0x00000020, 0x90a60120),
        makeWidget(0x14, hda::kWidgetPin,      0x0040058d, 0x00010014, 0x90171110, {0x02}),
        makeWidget(0x19, hda::kWidgetPin,      0x0040048b, 0x00003724, pin19Cfg),
        makeWidget(0x20, hda::kWidgetVendor,   0x00f00040),
        makeWidget(0x21, hda::kWidgetPin,      0x0040058d, 0x0001001c, 0x0421101f, {0x02, 0x03}),
        makeWidget(0x23, hda::kWidgetMixer,    0x0020010b, 0, 0, {0x19, 0x1a, 0x1b, 0x1d, 0x12}),
        makeWidget(0x24, hda::kWidgetSelector, 0x00300101, 0, 0, {0x12, 0x13, 0x18}),
    };
    for (const auto &w : list) c.widgets[c.numWidgets++] = w;
    return c;
}

int main() {
    CHECK(hda::encodeHDAFormat(48000, 16, 2)  == hda::kFormat48k16Stereo);
    CHECK(hda::encodeHDAFormat(48000, 24, 2)  == hda::kFormat48k24Stereo);
    CHECK(hda::encodeHDAFormat(44100, 24, 2)  == 0x4031);
    CHECK(hda::encodeHDAFormat(88200, 24, 2)  == 0x4831);
    CHECK(hda::encodeHDAFormat(96000, 24, 2)  == 0x0831);
    CHECK(hda::encodeHDAFormat(176400, 24, 2) == 0x5831);
    CHECK(hda::encodeHDAFormat(192000, 24, 2) == 0x1831);
    CHECK(hda::encodeHDAFormat(32000, 16, 2)  == 0);
    CHECK(hda::encodeHDAFormat(48000, 12, 2)  == 0);

    // Dell Latitude 7410 ALC295 (0x102809be) hidden Pin 0x19 combo-jack
    hda::Codec dellAlc = makeALC295Codec(0x102809be, 0x411111f0);
    const hda::Codec *refs[1] = { &dellAlc };
    hda::InputPlan inPlan {};
    hda::planInputs(refs, 1, 7, true, false, &inPlan);
    CHECK(inPlan.split == true);
    CHECK(inPlan.dellComboQuirk == true);
    CHECK(inPlan.externalFollowsHeadphones == true);
    CHECK(inPlan.path[hda::kInputPrimary].pin == 0x12 && inPlan.path[hda::kInputPrimary].adc == 0x07);
    CHECK(inPlan.path[hda::kInputExternal].pin == 0x19 && inPlan.path[hda::kInputExternal].adc == 0x08);

    // Non-Dell ALC295 without forceComboMic stays untouched
    hda::Codec otherAlc = makeALC295Codec(0x10251445, 0x411111f0);
    const hda::Codec *otherRefs[1] = { &otherAlc };
    hda::InputPlan otherPlan {};
    hda::planInputs(otherRefs, 1, 7, true, false, &otherPlan);
    CHECK(otherPlan.split == false && otherPlan.valid[hda::kInputPrimary] == true);

    // Single-ADC regression test
    hda::Codec singleAdc {};
    singleAdc.vendorID = 0x10ec0897;
    singleAdc.widgets[singleAdc.numWidgets++] = makeWidget(0x08, hda::kWidgetAudioIn, 0x0010051b, 0, 0, {0x23});
    singleAdc.widgets[singleAdc.numWidgets++] = makeWidget(0x23, hda::kWidgetSelector, 0x00300101, 0, 0, {0x12, 0x18});
    singleAdc.widgets[singleAdc.numWidgets++] = makeWidget(0x12, hda::kWidgetPin, 0x0040040b, hda::kPinCapsInput, 0x90a60120);
    singleAdc.widgets[singleAdc.numWidgets++] = makeWidget(0x18, hda::kWidgetPin, 0x0040048b, hda::kPinCapsInput | hda::kPinCapsPresence, 0x01a19030);
    const hda::Codec *singleRefs[1] = { &singleAdc };
    hda::InputPlan singlePlan {};
    hda::planInputs(singleRefs, 1, 4, true, false, &singlePlan);
    CHECK(singlePlan.split == false && singlePlan.micSwitch == true && singlePlan.switchJackPath.pin == 0x18);

    if (gFailures == 0) {
        std::printf("ALL IOAudioHDA v1.0.9+ UNIT TESTS PASSED (0 failures)\n");
        return 0;
    }
    return 1;
}
