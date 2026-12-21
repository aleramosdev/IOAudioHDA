//
//  IOAudioHDAEngine.cpp
//  IOAudioHDA
//
//  Copyright (c) 2026 chris1111. All rights reserved.
//

#include "IOAudioHDAEngine.hpp"
#include "IOAudioHDAController.hpp"
#include "HDARegisters.hpp"
#include "IOAudioStream.h"
#include "IOAudioBlitterLibDispatch.h"
#include "IOAudioLevelControl.h"
#include "IOAudioToggleControl.h"
#include "IOAudioDefines.h"

#include <IOKit/IOLib.h>
#include <kern/clock.h>

#define super IOAudioEngine
OSDefineMetaClassAndStructors(IOAudioHDAEngine, IOAudioEngine)

#define LOG(fmt, ...) IOLog("IOAudioHDA: " fmt "\n", ##__VA_ARGS__)

namespace {

constexpr UInt32   kDefaultSampleRate  = 48000;
constexpr UInt32   kChannels           = 2;
constexpr UInt32   kPollingFrames      = 32768;                // ~683 ms at 48 kHz (polling / Radeon ring)
constexpr UInt32   kIRQFrames          = 8192;                 // ~170 ms at 48 kHz (MSI/IOC default)
constexpr UInt32   kLowLatencyFrames   = 4096;                 // ~85 ms at 48 kHz (-iahdalowlatency)
constexpr UInt32   kBDLEntries         = 2;
constexpr UInt32   kBDLOffset          = 0;                    // BDL at the start of the DMA buffer
constexpr UInt32   kSampleOffsetInDMA  = 4096;                 // samples on the next page
constexpr UInt32   kSampleOffsetTimer  = 512;                  // safety margin under 5 ms polling at 48 kHz
constexpr UInt32   kSampleOffsetIRQ    = 256;                  // tighter latency under MSI/IOC at 48 kHz
constexpr UInt32   kSampleOffsetLowLat = 128;                  // ultra-low latency (-iahdalowlatency)
constexpr UInt32   kTimerPeriodMS      = 5;
constexpr uint8_t  kOutputStreamTag      = 1;
constexpr uint8_t  kInputStreamTag       = 2;
constexpr uint8_t  kHeadphoneStreamTag   = 3;
constexpr uint8_t  kLineOutStreamTag     = 4;
constexpr uint8_t  kFirstExtraStreamTag  = 5;            // other jacks: 5 to 9
constexpr uint8_t  kExternalMicStreamTag = 10;           // second independent input ADC
static_assert(kFirstExtraStreamTag + hda::kMaxOutputs - hda::kFirstExtraOutput - 1 <= 15, "stream tags are 4 bits");
constexpr uint64_t kNanosPerSecond  = 1000000000ULL;

struct BDLEntry {
    uint32_t addressLow;
    uint32_t addressHigh;
    uint32_t length;
    uint32_t flags;      // bit 0: interrupt on completion
};

uint64_t framesToNanos(uint64_t frames, uint32_t rate) {
    if (!rate) rate = kDefaultSampleRate;
    return (frames / rate) * kNanosPerSecond + ((frames % rate) * kNanosPerSecond) / rate;
}

UInt32 safetyOffsetForRate(UInt32 rate, bool irqDriven, bool lowLat, UInt32 bufFrames) {
    const UInt32 base = (irqDriven && lowLat) ? kSampleOffsetLowLat
                      : irqDriven ? kSampleOffsetIRQ
                      : kSampleOffsetTimer;
    UInt32 off = static_cast<UInt32>((static_cast<uint64_t>(base) * rate + kDefaultSampleRate - 1) / kDefaultSampleRate);
    if (off < 64) off = 64;
    if (off > bufFrames / 4) off = bufFrames / 4;
    return off;
}

IOAudioStreamFormat makePCMFormat(UInt32 bitDepth) {
    const bool is24 = (bitDepth == 24);
    IOAudioStreamFormat format = {
        kChannels,
        kIOAudioStreamSampleFormatLinearPCM,
        kIOAudioStreamNumericRepresentationSignedInt,
        static_cast<UInt8>(is24 ? 24 : 16),
        static_cast<UInt8>(is24 ? 32 : 16),
        static_cast<UInt8>(is24 ? kIOAudioStreamAlignmentHighByte : kIOAudioStreamAlignmentLowByte),
        kIOAudioStreamByteOrderLittleEndian,
        true,
        0
    };
    return format;
}

} // namespace

bool IOAudioHDAEngine::initWithController(IOAudioHDAController *owner, bool isInput, int outputGroup) {
    if (!owner || !super::init(nullptr)) return false;
    controller = owner;
    input = isInput;
    group = outputGroup;
    streamTag = isInput ? (group == hda::kInputExternal ? kExternalMicStreamTag : kInputStreamTag)
              : group == 1 ? kHeadphoneStreamTag
              : group == 2 ? kLineOutStreamTag
              : group >= hda::kFirstExtraOutput ? static_cast<uint8_t>(kFirstExtraStreamTag + (group - hda::kFirstExtraOutput))
              : kOutputStreamTag;
    return true;
}

// MARK: - DMA memory

bool IOAudioHDAEngine::allocateDMA() {
    // One physically contiguous buffer below 4 GB: BDL page, then worst-case sample buffer.
    const UInt32 dmaSize = kSampleOffsetInDMA + maxBufferSize;
    dmaBuffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task,
                    kIODirectionInOut | kIOMemoryHostPhysicallyContiguous | kIOMemoryMapperNone, dmaSize, 0x00000000FFFFF000ULL);
    if (!dmaBuffer) {
        LOG("cannot allocate the DMA buffer");
        return false;
    }
    if (dmaBuffer->prepare() != kIOReturnSuccess) {
        LOG("cannot prepare the DMA buffer");
        OSSafeReleaseNULL(dmaBuffer);
        return false;
    }
    bzero(dmaBuffer->getBytesNoCopy(), dmaSize);

    // Bus address through IODMACommand using the device's AppleVTD IOMapper (when VT-d is active).
    IOMapper *mapper = controller ? controller->getDMAMapper() : nullptr;
    dmaCommand = IODMACommand::withSpecification(kIODMACommandOutputHost64, 32, 0,
                                                 IODMACommand::kMapped, 0, 1, mapper);
    if (!dmaCommand || dmaCommand->setMemoryDescriptor(dmaBuffer) != kIOReturnSuccess) {
        LOG("cannot prepare the DMA command");
        return false;
    }

    IODMACommand::Segment64 segment {};
    UInt64 offset = 0;
    UInt32 numSegments = 1;
    if (dmaCommand->gen64IOVMSegments(&offset, &segment, &numSegments) != kIOReturnSuccess ||
        numSegments != 1 || segment.fLength < dmaSize) {
        LOG("DMA buffer is not one contiguous segment");
        return false;
    }
    dmaAddress = segment.fIOVMAddr;

    sampleBuffer = static_cast<uint8_t *>(dmaBuffer->getBytesNoCopy()) + kSampleOffsetInDMA;
    updateBDL();
    LOG("DMA buffer at 0x%llx (%u bytes)", dmaAddress, dmaSize);
    return true;
}

void IOAudioHDAEngine::updateBDL() {
    if (!dmaBuffer || !bufferSize) return;
    const bool useIOC = controller && controller->usingHardwareInterrupts() && !irqFallback;
    auto *bdl = reinterpret_cast<BDLEntry *>(static_cast<uint8_t *>(dmaBuffer->getBytesNoCopy()) + kBDLOffset);
    const UInt32 entryLen = bufferSize / kBDLEntries;
    for (UInt32 i = 0; i < kBDLEntries; i++) {
        uint64_t address = dmaAddress + kSampleOffsetInDMA + static_cast<uint64_t>(i) * entryLen;
        bdl[i].addressLow  = OSSwapHostToLittleInt32(static_cast<uint32_t>(address));
        bdl[i].addressHigh = OSSwapHostToLittleInt32(static_cast<uint32_t>(address >> 32));
        bdl[i].length      = OSSwapHostToLittleInt32(entryLen);
        bdl[i].flags       = (useIOC && i == kBDLEntries - 1) ? OSSwapHostToLittleInt32(1) : 0;
    }
}

void IOAudioHDAEngine::releaseDMA() {
    if (dmaCommand) {
        dmaCommand->clearMemoryDescriptor();
        OSSafeReleaseNULL(dmaCommand);
    }
    if (dmaBuffer) {
        dmaBuffer->complete();
        OSSafeReleaseNULL(dmaBuffer);
    }
    sampleBuffer = nullptr;
}

// MARK: - Stream descriptor

bool IOAudioHDAEngine::resetStream() {
    uint32_t sd = controller->streamBase(input, group);

    stopStream();

    controller->write8(sd + hda::kSDCTL0, controller->read8(sd + hda::kSDCTL0) | hda::kSDCTLReset);
    uint32_t wait = 0;
    while (!(controller->read8(sd + hda::kSDCTL0) & hda::kSDCTLReset)) {
        if (++wait > 1000) { LOG("stream did not enter reset"); return false; }
        IODelay(10);
    }
    IODelay(10);
    controller->write8(sd + hda::kSDCTL0, controller->read8(sd + hda::kSDCTL0) & ~hda::kSDCTLReset);
    wait = 0;
    while (controller->read8(sd + hda::kSDCTL0) & hda::kSDCTLReset) {
        if (++wait > 1000) { LOG("stream did not leave reset"); return false; }
        IODelay(10);
    }

    controller->write32(sd + hda::kSDCBL, bufferSize);
    controller->write16(sd + hda::kSDLVI, kBDLEntries - 1);
    controller->write16(sd + hda::kSDFMT, hdaFormat);
    uint64_t bdlAddress = dmaAddress + kBDLOffset;
    controller->write32(sd + hda::kSDBDPL, static_cast<uint32_t>(bdlAddress));
    controller->write32(sd + hda::kSDBDPU, static_cast<uint32_t>(bdlAddress >> 32));
    controller->write8(sd + hda::kSDCTL2, static_cast<uint8_t>((controller->read8(sd + hda::kSDCTL2) & 0x0F) | (streamTag << 4)));
    controller->write8(sd + hda::kSDSTS, hda::kSDSTSClearAll);
    updateLatency();
    return true;
}

void IOAudioHDAEngine::updateLatency() {
    if (!controller || !bytesPerFrame) return;
    uint32_t sd = controller->streamBase(input, group);
    uint16_t fifoBytes = controller->read16(sd + hda::kSDFIFOS);
    // Intel PCHs may report SDnFIFOS = 0 before the first SDnFMT write; fall back to a 32-frame floor.
    UInt32 fifoFrames = fifoBytes ? (fifoBytes / bytesPerFrame) : 32u;
    UInt32 latencyFrames = fifoFrames + controller->getConverterDelayFrames(input, group);
    if (input) setInputSampleLatency(latencyFrames);
    else       setOutputSampleLatency(latencyFrames);
}

void IOAudioHDAEngine::stopStream() {
    uint32_t sd = controller->streamBase(input, group);
    uint8_t ctl = controller->read8(sd + hda::kSDCTL0);
    if (!(ctl & hda::kSDCTLRun)) return;

    controller->write8(sd + hda::kSDCTL0, ctl & ~(hda::kSDCTLRun | hda::kSDCTLIOCE));
    for (uint32_t wait = 0; wait < 1000 && (controller->read8(sd + hda::kSDCTL0) & hda::kSDCTLRun); wait++) {
        IODelay(10);
    }
    controller->write8(sd + hda::kSDSTS, hda::kSDSTSClearAll);
}

// MARK: - IOAudioEngine

bool IOAudioHDAEngine::initHardware(IOService *provider) {
    if (!super::initHardware(provider)) return false;

    const bool useIRQ = controller->usingHardwareInterrupts();
    framesPerBuffer = (useIRQ && !controller->onRadeonGraphics())
                    ? (controller->lowLatencyMode() ? kLowLatencyFrames : kIRQFrames)
                    : kPollingFrames;

    uint32_t pcmCaps = controller->getPCMCaps(input, group);
    hdaFormat = controller->streamFormatFor(input, group);
    bool supports24 = controller->supports24Bit(input, group);
    bool supports16 = (pcmCaps & hda::kPCMBit16) != 0 || !supports24;

    currentSampleRate = kDefaultSampleRate;
    if (!(pcmCaps & hda::kPCMRate48k)) {
        for (uint32_t i = 0; i < hda::kNumSampleRateSpecs; i++) {
            if (pcmCaps & hda::kSampleRateSpecs[i].capBit) {
                currentSampleRate = hda::kSampleRateSpecs[i].rate;
                break;
            }
        }
    }
    currentBitDepth = supports24 ? 24 : 16;
    deepSamples = (currentBitDepth == 24);
    bytesPerFrame = kChannels * (deepSamples ? 4 : 2);
    maxBufferSize = framesPerBuffer * kChannels * (supports24 ? 4 : 2);
    bufferSize = framesPerBuffer * bytesPerFrame;
    hdaFormat = hda::encodeHDAFormat(currentSampleRate, currentBitDepth, kChannels);
    if (!hdaFormat) {
        currentSampleRate = kDefaultSampleRate;
        currentBitDepth = 16;
        deepSamples = false;
        bytesPerFrame = kChannels * 2;
        bufferSize = framesPerBuffer * bytesPerFrame;
        hdaFormat = hda::kFormat48k16Stereo;
    }

    setDescription(input ? controller->inputName(group) : controller->outputDeviceName(group));

    IOAudioSampleRate rate = { currentSampleRate, 0 };
    setSampleRate(&rate);
    setNumSampleFramesPerBuffer(framesPerBuffer);
    setProperty("IOAudioHDABufferFrames", framesPerBuffer, 32);
    nanoseconds_to_absolutetime(framesToNanos(framesPerBuffer / 2, currentSampleRate), &minWrapIntervalAbs);
    UInt32 offset = safetyOffsetForRate(currentSampleRate, useIRQ && !irqFallback,
                                        controller->lowLatencyMode(), framesPerBuffer);
    if (input) setInputSampleOffset(offset);   // clients read this far behind the DMA position
    else       setSampleOffset(offset);        // clients write this far ahead of it
    updateLatency();

    if (!allocateDMA()) return false;

    IOAudioStream *stream = new IOAudioStream;
    if (!stream || !stream->initWithAudioEngine(this,
            input ? kIOAudioStreamDirectionInput : kIOAudioStreamDirectionOutput, 1, input ? "Input" : "Output")) {
        LOG("cannot create the %s stream", input ? "input" : "output");
        OSSafeReleaseNULL(stream);
        return false;
    }
    UInt32 terminal = input ? controller->inputTerminalType(group) : controller->outputTerminalType(group);
    if (terminal) stream->setTerminalType(terminal);

    stream->setSampleBuffer(sampleBuffer, bufferSize);

    const UInt32 bitDepths[2] = { 16, 24 };
    uint32_t formatCount = 0;
    char fmtSummary[128] = "";
    for (UInt32 bd : bitDepths) {
        if ((bd == 16 && !supports16) || (bd == 24 && !supports24)) continue;
        IOAudioStreamFormat fmt = makePCMFormat(bd);
        for (uint32_t i = 0; i < hda::kNumSampleRateSpecs; i++) {
            if (!(pcmCaps & hda::kSampleRateSpecs[i].capBit)) continue;
            IOAudioSampleRate sr = { hda::kSampleRateSpecs[i].rate, 0 };
            stream->addAvailableFormat(&fmt, &sr, &sr);
            formatCount++;
        }
        char item[24];
        snprintf(item, sizeof(item), "%s%u-bit", fmtSummary[0] ? ", " : "", static_cast<unsigned>(bd));
        strlcat(fmtSummary, item, sizeof(fmtSummary));
    }
    if (!formatCount) {
        IOAudioStreamFormat fallback = makePCMFormat(16);
        stream->addAvailableFormat(&fallback, &rate, &rate);
        strlcpy(fmtSummary, "16-bit", sizeof(fmtSummary));
    }

    IOAudioStreamFormat initialFormat = makePCMFormat(currentBitDepth);
    stream->setFormat(&initialFormat, false);
    addAudioStream(stream);
    stream->release();

    controller->setConverterFormat(input, group, hdaFormat);
    setProperty("IOAudioHDAPCMFormats", fmtSummary);

    createControls();
    createDataSource();

    timer = IOTimerEventSource::timerEventSource(this, timerFired);
    if (!timer || getWorkLoop()->addEventSource(timer) != kIOReturnSuccess) {
        LOG("cannot create the engine timer");
        OSSafeReleaseNULL(timer);
        return false;
    }

    setProperty("IOAudioHDASampleBits", currentBitDepth, 32);
    LOG("%s engine ready: %u Hz, %u ch, %u-bit (%s), %u frames, stream at 0x%x", input ? "input" : "output",
        static_cast<unsigned>(currentSampleRate), kChannels, static_cast<unsigned>(currentBitDepth),
        fmtSummary, static_cast<unsigned>(framesPerBuffer), controller->streamBase(input, group));
    return true;
}

void IOAudioHDAEngine::stop(IOService *provider) {
    if (timer) {
        timer->cancelTimeout();
        if (getWorkLoop()) getWorkLoop()->removeEventSource(timer);
    }
    if (controller && dmaAddress) {
        controller->detachStreamInterrupt(controller->streamIndex(input, group), this);
        stopStream();
        controller->stopConverters(input, group);
    }
    super::stop(provider);
}

void IOAudioHDAEngine::free() {
    OSSafeReleaseNULL(dataSource);
    OSSafeReleaseNULL(timer);
    releaseDMA();
    super::free();
}

IOReturn IOAudioHDAEngine::performAudioEngineStart() {
    if (sampleBuffer && bufferSize) bzero(sampleBuffer, bufferSize);
    updateBDL();
    if (!resetStream()) return kIOReturnError;
    controller->startConverters(input, group, streamTag);
    restoreLevels();   // a shared DAC takes this device's own volume

    lastFrame = 0;
    lastWrapTime = 0;
    irqWrapCount = 0;
    irqActive = controller->usingHardwareInterrupts() && !irqFallback;
    running = true;

    uint32_t sd = controller->streamBase(input, group);
    uint32_t sdIdx = controller->streamIndex(input, group);
    controller->resetStreamPositionTracking(sdIdx);
    if (irqActive) {
        controller->attachStreamInterrupt(sdIdx, this);
    }

    AbsoluteTime stamp = 0;
    clock_get_uptime(&stamp);
    lastWrapTime = stamp;
    uint8_t startBits = hda::kSDCTLRun | (irqActive ? hda::kSDCTLIOCE : 0);
    controller->write8(sd + hda::kSDCTL0, controller->read8(sd + hda::kSDCTL0) | startBits);
    takeTimeStamp(false, &stamp);

    UInt32 watchdogMS = static_cast<UInt32>((framesToNanos(framesPerBuffer, currentSampleRate) * 2ULL) / 1000000ULL + 100ULL);
    if (watchdogMS < 350) watchdogMS = 350;
    timer->setTimeoutMS(irqActive ? watchdogMS : kTimerPeriodMS);
    LOG("%s engine started (%s)", input ? "input" : "output", irqActive ? "MSI/IOC" : "5 ms timer");
    return kIOReturnSuccess;
}

IOReturn IOAudioHDAEngine::performAudioEngineStop() {
    running = false;
    irqActive = false;
    timer->cancelTimeout();
    controller->detachStreamInterrupt(controller->streamIndex(input, group), this);
    stopStream();
    controller->stopConverters(input, group);
    if (sampleBuffer && bufferSize) bzero(sampleBuffer, bufferSize);
    LOG("%s engine stopped", input ? "input" : "output");
    return kIOReturnSuccess;
}

IOReturn IOAudioHDAEngine::performFormatChange(IOAudioStream *audioStream,
                                               const IOAudioStreamFormat *newFormat,
                                               const IOAudioSampleRate *newSampleRate) {
    if (!audioStream || !newFormat) return kIOReturnBadArgument;
    if (newFormat->fNumChannels != kChannels) return kIOReturnBadArgument;
    const bool valid16 = (newFormat->fBitDepth == 16 && newFormat->fBitWidth == 16);
    const bool valid24 = (newFormat->fBitDepth == 24 && newFormat->fBitWidth == 32);
    if (!valid16 && !valid24) return kIOReturnBadArgument;

    UInt32 targetRate = newSampleRate ? newSampleRate->whole : currentSampleRate;
    uint32_t caps = controller->getPCMCaps(input, group);
    bool rateSupported = false;
    for (uint32_t i = 0; i < hda::kNumSampleRateSpecs; i++) {
        if (hda::kSampleRateSpecs[i].rate == targetRate) {
            rateSupported = (caps & hda::kSampleRateSpecs[i].capBit) != 0;
            break;
        }
    }
    if (!rateSupported) return kIOReturnBadArgument;
    if (valid24 && !controller->supports24Bit(input, group)) return kIOReturnBadArgument;

    uint16_t encoded = hda::encodeHDAFormat(targetRate, newFormat->fBitDepth, newFormat->fNumChannels);
    if (!encoded) return kIOReturnBadArgument;

    uint32_t newBytesPerFrame = (newFormat->fBitWidth / 8) * newFormat->fNumChannels;
    uint32_t newBufferSize = framesPerBuffer * newBytesPerFrame;
    if (newBufferSize == 0 || newBufferSize > maxBufferSize) return kIOReturnBadArgument;

    currentSampleRate = targetRate;
    currentBitDepth = newFormat->fBitDepth;
    deepSamples = (currentBitDepth == 24);
    bytesPerFrame = newBytesPerFrame;
    bufferSize = newBufferSize;
    hdaFormat = encoded;

    audioStream->setSampleBuffer(sampleBuffer, bufferSize);
    updateBDL();
    nanoseconds_to_absolutetime(framesToNanos(framesPerBuffer / 2, currentSampleRate), &minWrapIntervalAbs);
    UInt32 offset = safetyOffsetForRate(currentSampleRate, controller->usingHardwareInterrupts() && !irqFallback,
                                        controller->lowLatencyMode(), framesPerBuffer);
    if (input) setInputSampleOffset(offset);
    else       setSampleOffset(offset);
    updateLatency();

    controller->setConverterFormat(input, group, hdaFormat);
    setProperty("IOAudioHDASampleBits", currentBitDepth, 32);
    LOG("%s format changed: %u Hz, %u-bit (SDFMT=0x%04x)",
        input ? "input" : "output", static_cast<unsigned>(currentSampleRate),
        static_cast<unsigned>(currentBitDepth), hdaFormat);
    return kIOReturnSuccess;
}

uint32_t IOAudioHDAEngine::readPositionFrames() {
    uint32_t bytes = controller->readStreamPosition(controller->streamIndex(input, group));
    if (!bufferSize || !bytesPerFrame || bytes >= bufferSize) bytes = 0;
    return bytes / bytesPerFrame;
}

UInt32 IOAudioHDAEngine::getCurrentSampleFrame() {
    if (!running) return 0;
    return readPositionFrames();
}

void IOAudioHDAEngine::checkWrap() {
    uint64_t now = 0;
    clock_get_uptime(&now);
    uint32_t frame = readPositionFrames();

    if (frame < lastFrame) {
        // The buffer wrapped `frame` frames ago: report the exact wrap time.
        uint64_t elapsed = 0;
        nanoseconds_to_absolutetime(framesToNanos(frame, currentSampleRate), &elapsed);
        AbsoluteTime stamp = now - elapsed;
        takeTimeStamp(true, &stamp);
    }
    lastFrame = frame;
}

void IOAudioHDAEngine::handleInterruptWrap(uint64_t now, uint32_t lpib) {
    if (!running) return;
    uint32_t frame = (bufferSize && bytesPerFrame && lpib < bufferSize) ? (lpib / bytesPerFrame) : 0;
    uint64_t elapsed = 0;
    if (frame < framesPerBuffer / 2) {
        nanoseconds_to_absolutetime(framesToNanos(frame, currentSampleRate), &elapsed);
    }
    AbsoluteTime stamp = (now > elapsed) ? (now - elapsed) : now;
    if (lastWrapTime && (stamp <= lastWrapTime || (stamp - lastWrapTime) < minWrapIntervalAbs)) {
        return;
    }
    lastWrapTime = stamp;
    takeTimeStamp(true, &stamp);
    lastFrame = frame;
    irqWrapCount++;
    irqMissStreak = 0;
}

void IOAudioHDAEngine::timerFired(OSObject *owner, IOTimerEventSource *sender) {
    IOAudioHDAEngine *self = OSDynamicCast(IOAudioHDAEngine, owner);
    if (!self || !self->running) return;
    if (self->irqActive) {
        if (self->irqWrapCount > 0) return;
        self->irqMissStreak++;
        LOG("%s stream received no DMA interrupt (miss #%u), falling back to 5 ms timer",
            self->input ? "input" : "output", static_cast<unsigned>(self->irqMissStreak));
        self->irqActive = false;
        if (self->irqMissStreak >= 2) self->irqFallback = true;
        UInt32 offset = safetyOffsetForRate(self->currentSampleRate, false, false, self->framesPerBuffer);
        if (self->input) self->setInputSampleOffset(offset);
        else             self->setSampleOffset(offset);
        uint32_t sd = self->controller->streamBase(self->input, self->group);
        self->controller->write8(sd + hda::kSDCTL0, self->controller->read8(sd + hda::kSDCTL0) & ~hda::kSDCTLIOCE);
        self->controller->detachStreamInterrupt(self->controller->streamIndex(self->input, self->group), self);
    }
    self->checkWrap();
    sender->setTimeoutMS(kTimerPeriodMS);
}

// MARK: - Volume and mute

// Software volume: 63 steps of 1 dB below 0 dB, step 0 is silence. Gains in 1/32768.
static const SInt32 kSoftwareGain[64] = {
        0,    26,    29,    33,    37,    41,    46,    52,
       58,    65,    73,    82,    92,   104,   116,   130,
      146,   164,   184,   207,   232,   260,   292,   328,
      368,   413,   463,   519,   583,   654,   734,   823,
      924,  1036,  1163,  1305,  1464,  1642,  1843,  2068,
     2320,  2603,  2920,  3277,  3677,  4125,  4629,  5193,
     5827,  6538,  7336,  8231,  9235, 10362, 11627, 13045,
    14637, 16423, 18427, 20675, 23198, 26029, 29205, 32768,
};
constexpr uint32_t kSoftwareSteps = 63;

bool IOAudioHDAEngine::createControls() {
    uint32_t steps = 0, stepSize = 0, offset = 0;
    if (!controller->getVolumeRange(input, group, &steps, &stepSize, &offset)) {
        if (input) {
            LOG("no input amp: level stays fixed");
            return false;
        }
        // No amp to set on this output: the same controls, applied to the samples.
        softwareVolume = true;
        steps = kSoftwareSteps;
        stepSize = 3;                 // (3 + 1) * 0.25 dB = 1 dB per step
        offset = kSoftwareSteps;      // 0 dB at the top
        LOG("no output amp: software volume");
    }

    // Each step is (stepSize + 1) * 0.25 dB; step `offset` is 0 dB.
    SInt32 quarterDBPerStep = static_cast<SInt32>(stepSize) + 1;
    IOFixed minDB = -static_cast<IOFixed>(offset) * quarterDBPerStep * (65536 / 4);
    IOFixed maxDB = (static_cast<IOFixed>(steps) - static_cast<IOFixed>(offset)) * quarterDBPerStep * (65536 / 4);

    // An amp that has gain steps only ignores the mute bit: the mute control then silences the samples.
    if (!input && !softwareVolume && !controller->outputCanMute(group)) {
        softwareMute = true;
        LOG("output amp cannot mute: software mute");
    }
    if (!input) {
        setProperty("IOAudioHDAMuteMode", softwareVolume ? "sample-volume"
                   : softwareMute ? "sample-fallback" : "hardware");
        setProperty("IOAudioHDAMuted", static_cast<UInt32>(0), 32);
    }

    SInt32 zeroDbStep = static_cast<SInt32>(offset ? offset : steps);
    if (!input && quarterDBPerStep > 0) {
        SInt32 attenSteps = (15 * 4) / quarterDBPerStep;
        SInt32 safeFloor = static_cast<SInt32>(steps / 2);
        volume = (zeroDbStep > attenSteps) ? (zeroDbStep - attenSteps) : safeFloor;
        if (volume < safeFloor) volume = safeFloor;
    } else {
        volume = zeroDbStep;
    }
    muted = false;
    levelSteps = steps;
    leftLevel = rightLevel = volume;
    UInt32 usage = input ? kIOAudioControlUsageInput : kIOAudioControlUsageOutput;

    // Outputs: one level for the left channel and one for the right, and no main level, like
    // AppleHDA. macOS then drives both from its own volume slider and shows the balance slider
    // (with a main level as well, it reports no balance for the device).
    if (!input) {
        static const struct { UInt32 id; const char *name; IOAudioControl::IntValueChangeHandler handler; } channels[2] = {
            { kIOAudioControlChannelIDDefaultLeft, kIOAudioControlChannelNameLeft, leftChanged },
            { kIOAudioControlChannelIDDefaultRight, kIOAudioControlChannelNameRight, rightChanged },
        };
        IOAudioLevelControl *sides[2] = {};
        for (int c = 0; c < 2; c++) {
            sides[c] = IOAudioLevelControl::createVolumeControl(
                volume, 0, static_cast<SInt32>(steps), minDB, maxDB, channels[c].id, channels[c].name, 0, usage);
        }
        if (sides[0] && sides[1]) {
            for (int c = 0; c < 2; c++) {
                sides[c]->setValueChangeHandler(channels[c].handler, this);
                addDefaultAudioControl(sides[c]);
            }
            hasBalance = true;
        }
        for (int c = 0; c < 2; c++) if (sides[c]) sides[c]->release();
    }
    applyLevels();

    if (!hasBalance) {
        IOAudioLevelControl *level = IOAudioLevelControl::createVolumeControl(
            volume, 0, static_cast<SInt32>(steps), minDB, maxDB,
            kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll, 0, usage);
        if (level) {
            level->setValueChangeHandler(volumeChanged, this);
            addDefaultAudioControl(level);
            level->release();
        }
    }

    IOAudioToggleControl *mute = IOAudioToggleControl::createMuteControl(
        false, kIOAudioControlChannelIDAll, kIOAudioControlChannelNameAll, 0, usage);
    if (mute) {
        mute->setValueChangeHandler(muteChanged, this);
        addDefaultAudioControl(mute);
        mute->release();
    }

    LOG("%s level: %u steps of %d.%02d dB, 0 dB at step %u", input ? "input" : "output", steps,
        quarterDBPerStep / 4, (quarterDBPerStep % 4) * 25, offset);
    return true;
}

// The device ID macOS keeps settings under is "class:location:local ID", and engines have no
// location: the engines of a second controller (the HDMI controller of a graphics card) would
// get the same IDs as those of the analog controller, and macOS would show only one of them.
// Engines of a controller with digital outputs only get the PCI location in their local ID;
// the analog ones keep the IDs they always had, so saved settings stay.
OSString *IOAudioHDAEngine::getLocalUniqueID() {
    const char *tag = controller ? controller->digitalOnlyTag() : nullptr;
    if (!tag || !tag[0]) return IOAudioEngine::getLocalUniqueID();
    char text[64];
    snprintf(text, sizeof(text), "hdmi-%s-%lx", tag, static_cast<unsigned long>(index));
    return OSString::withCString(text);
}

void IOAudioHDAEngine::restoreLevels() {
    applyLevels();
}

void IOAudioHDAEngine::applyLevels() {
    if (softwareVolume) {
        SInt32 left = muted ? 0 : (hasBalance ? leftLevel : volume);
        SInt32 right = muted ? 0 : (hasBalance ? rightLevel : volume);
        if (left < 0) left = 0;
        if (right < 0) right = 0;
        if (left > static_cast<SInt32>(kSoftwareSteps)) left = kSoftwareSteps;
        if (right > static_cast<SInt32>(kSoftwareSteps)) right = kSoftwareSteps;
        gainLeft = kSoftwareGain[left];
        gainRight = kSoftwareGain[right];
        return;
    }
    // Mute in the amp, unless the amp cannot: then the samples are silenced and the amp stays unmuted.
    bool ampMute = muted && !softwareMute;
    if (softwareMute) {
        gainLeft = gainRight = muted ? 0 : 32768;
    }
    if (input || !hasBalance) {
        controller->setVolume(input, group, static_cast<uint32_t>(volume), ampMute);
        return;
    }
    // Each channel at its own level; the mute control silences both.
    controller->setOutputLevels(group, static_cast<uint32_t>(leftLevel), static_cast<uint32_t>(rightLevel), ampMute, ampMute);
}

IOReturn IOAudioHDAEngine::volumeChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue) {
    IOAudioHDAEngine *self = OSDynamicCast(IOAudioHDAEngine, target);
    if (!self || newValue < 0) return kIOReturnBadArgument;
    self->volume = newValue;
    self->applyLevels();
    return kIOReturnSuccess;
}

IOReturn IOAudioHDAEngine::muteChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue) {
    IOAudioHDAEngine *self = OSDynamicCast(IOAudioHDAEngine, target);
    if (!self) return kIOReturnBadArgument;
    self->muted = newValue != 0;
    self->setProperty("IOAudioHDAMuted", static_cast<UInt32>(self->muted ? 1 : 0), 32);
    LOG("%s mute %s (sample fallback %s)", self->input ? "input" : self->controller->outputName(self->group),
        self->muted ? "on" : "off", self->softwareMute ? "enabled" : "disabled");
    self->applyLevels();
    return kIOReturnSuccess;
}

IOReturn IOAudioHDAEngine::leftChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue) {
    IOAudioHDAEngine *self = OSDynamicCast(IOAudioHDAEngine, target);
    if (!self || newValue < 0) return kIOReturnBadArgument;
    self->leftLevel = newValue > static_cast<SInt32>(self->levelSteps) ? static_cast<SInt32>(self->levelSteps) : newValue;
    self->applyLevels();
    return kIOReturnSuccess;
}

IOReturn IOAudioHDAEngine::rightChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue) {
    IOAudioHDAEngine *self = OSDynamicCast(IOAudioHDAEngine, target);
    if (!self || newValue < 0) return kIOReturnBadArgument;
    self->rightLevel = newValue > static_cast<SInt32>(self->levelSteps) ? static_cast<SInt32>(self->levelSteps) : newValue;
    self->applyLevels();
    return kIOReturnSuccess;
}

// MARK: - Data source (headphones / external microphone)

void IOAudioHDAEngine::createDataSource() {
    SInt32 values[3];
    const char *names[3];
    uint32_t count;
    SInt32 initial;
    if (!input && controller->outputSource(group, &values[0], &names[0])) {
        // One device per output: a single source naming what this device is (headphones icon).
        count = 1;
        initial = values[0];
    } else if (input && controller->inputSource(group, &values[0], &names[0])) {
        count = 1;
        initial = values[0];
    } else {
        count = controller->dataSources(input, values, names, 3);
        if (count < (input ? 1u : 2u)) return;   // an input is named even when it is the only one
        initial = controller->currentDataSource(input);
    }
    dataSource = input
        ? IOAudioSelectorControl::createInputSelector(initial, kIOAudioControlChannelIDAll)
        : IOAudioSelectorControl::createOutputSelector(initial, kIOAudioControlChannelIDAll);
    if (!dataSource) return;

    for (uint32_t i = 0; i < count; i++) dataSource->addAvailableSelection(values[i], names[i]);
    dataSource->setValueChangeHandler(dataSourceChanged, this);
    addDefaultAudioControl(dataSource);   // the engine keeps its own reference in dataSource
    LOG("%s data source selector ready (%u sources)", input ? "input" : "output", count);
}

// One device per output: its single data source carries the output's name, and Sound settings
// show that name. The selection is removed and added again with the new name (the family's
// replaceAvailableSelection would put a bare string where the selection dictionary is).
void IOAudioHDAEngine::renameDataSource() {
    if (!dataSource || input) return;
    SInt32 value = 0;
    const char *name = nullptr;
    if (!controller->outputSource(group, &value, &name) || !name) return;
    if (dataSource->removeAvailableSelection(value) != kIOReturnSuccess) return;
    if (dataSource->addAvailableSelection(value, name) != kIOReturnSuccess) {
        dataSource->addAvailableSelection(value, name);   // never leave the selector empty
    }
}

void IOAudioHDAEngine::notifyDataSource(SInt32 value) {
    if (!dataSource) return;
    OSNumber *number = OSNumber::withNumber(static_cast<unsigned long long>(static_cast<UInt32>(value)), 32);
    if (number) {
        dataSource->hardwareValueChanged(number);   // tells CoreAudio, which updates the icon and name
        number->release();
    }
}

IOReturn IOAudioHDAEngine::dataSourceChanged(OSObject *target, IOAudioControl *control, SInt32 oldValue, SInt32 newValue) {
    IOAudioHDAEngine *self = OSDynamicCast(IOAudioHDAEngine, target);
    if (!self) return kIOReturnBadArgument;
    self->controller->selectDataSource(self->input, newValue);
    return kIOReturnSuccess;
}

// MARK: - Sample conversion

IOReturn IOAudioHDAEngine::clipOutputSamples(const void *mixBuf, void *sampleBuf, UInt32 firstSampleFrame,
                                             UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                                             IOAudioStream *audioStream) {
    if (!mixBuf || !sampleBuf || !streamFormat) return kIOReturnBadArgument;
    if (firstSampleFrame + numSampleFrames > framesPerBuffer) return kIOReturnBadArgument;

    UInt32 channels = streamFormat->fNumChannels;
    const Float32 *src = static_cast<const Float32 *>(mixBuf) + firstSampleFrame * channels;

    // 24-bit samples: full-scale 32-bit values, of which the codec takes the upper 24 bits.
    // (Radeon controllers only have HDMI and DisplayPort converters, which stay 16-bit, so the
    // cache flush at the end of this function belongs to the 16-bit path alone.)
    if (deepSamples) {
        SInt32 *deep = static_cast<SInt32 *>(sampleBuf) + firstSampleFrame * channels;
        IOAF_Float32ToNativeInt32(src, deep, numSampleFrames * channels);
        if ((softwareVolume || softwareMute) && channels) {
            SInt32 left = gainLeft, right = gainRight;
            if (left != 32768 || right != 32768) {
                for (UInt32 frame = 0; frame < numSampleFrames; frame++) {
                    SInt32 *sample = deep + frame * channels;
                    for (UInt32 c = 0; c < channels; c++) {
                        SInt64 gain = c ? right : left;
                        sample[c] = static_cast<SInt32>((static_cast<SInt64>(sample[c]) * gain) >> 15);
                    }
                }
            }
        }
        return kIOReturnSuccess;
    }

    SInt16 *dst = static_cast<SInt16 *>(sampleBuf) + firstSampleFrame * channels;
    IOAF_Float32ToNativeInt16(src, dst, numSampleFrames * channels);

    // Software volume (outputs without an amp) and software mute: channel 0 left, the others right.
    if ((softwareVolume || softwareMute) && channels) {
        SInt32 left = gainLeft, right = gainRight;
        if (left != 32768 || right != 32768) {
            for (UInt32 frame = 0; frame < numSampleFrames; frame++) {
                SInt16 *sample = dst + frame * channels;
                for (UInt32 c = 0; c < channels; c++) {
                    SInt32 gain = c ? right : left;
                    sample[c] = static_cast<SInt16>((static_cast<SInt32>(sample[c]) * gain) >> 15);
                }
            }
        }
    }

    // Radeon HDMI controllers may read the ring straight from memory without
    // snooping the CPU caches: push the frames we just wrote out to memory so
    // the controller never plays stale data from the previous lap.
    if (!input && controller && controller->onRadeonGraphics() && numSampleFrames) {
        const uintptr_t line = 64;
        uintptr_t first = reinterpret_cast<uintptr_t>(dst) & ~(line - 1);
        uintptr_t last = reinterpret_cast<uintptr_t>(dst + numSampleFrames * channels) - 1;
        __asm__ volatile("mfence" ::: "memory");
        for (uintptr_t p = first; p <= last; p += line)
            __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
        __asm__ volatile("mfence" ::: "memory");
    }
    return kIOReturnSuccess;
}

IOReturn IOAudioHDAEngine::convertInputSamples(const void *sampleBuf, void *destBuf, UInt32 firstSampleFrame,
                                               UInt32 numSampleFrames, const IOAudioStreamFormat *streamFormat,
                                               IOAudioStream *audioStream) {
    if (!sampleBuf || !destBuf || !streamFormat) return kIOReturnBadArgument;
    if (firstSampleFrame + numSampleFrames > framesPerBuffer) return kIOReturnBadArgument;

    // The destination is the client buffer: it starts at its own beginning.
    UInt32 channels = streamFormat->fNumChannels;
    if (deepSamples) {
        const SInt32 *deep = static_cast<const SInt32 *>(sampleBuf) + firstSampleFrame * channels;
        IOAF_NativeInt32ToFloat32(deep, static_cast<Float32 *>(destBuf), numSampleFrames * channels);
        return kIOReturnSuccess;
    }
    const SInt16 *src = static_cast<const SInt16 *>(sampleBuf) + firstSampleFrame * channels;
    IOAF_NativeInt16ToFloat32(src, static_cast<Float32 *>(destBuf), numSampleFrames * channels);
    return kIOReturnSuccess;
}
