/*
 * Copyright (C) 2026 Glass. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

// Glass: sound played by a web page goes out through the GPU process. A web process with a restricted token can't
// open WASAPI (the audio service refuses it), so on Windows the web process's audio sink copies the decoded samples
// into memory it shares with the GPU process, which plays them with a real audio sink.
//
// The shared memory is a RemoteAudioRingHeader followed by `slotCount` slots of `slotFrames` frames each, 32-bit
// float, interleaved. The web process fills slots in order and counts them in `written`; the GPU process plays them
// in order, counts them in `consumed` and signals the stream's wake-up after each one. Both counters only grow.

#if USE(GSTREAMER) && OS(WINDOWS)

#include "GRefPtrGStreamer.h"
#include <atomic>
#include <gst/gst.h>
#include <optional>
#include <span>
#include <wtf/Function.h>
#include <wtf/Seconds.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/ThreadSafeWeakPtr.h>
#include <wtf/text/WTFString.h>

namespace WebCore {

struct RemoteAudioRingHeader {
    std::atomic<uint64_t> written; // web process: slots filled
    std::atomic<uint64_t> consumed; // GPU process: slots taken to play (or dropped by a flush)
    std::atomic<uint64_t> flushTo; // web process: the GPU process drops slots before this one unplayed
    std::atomic<int64_t> queuedNanoseconds; // GPU process: audio taken but not yet heard
    uint64_t reserved[4];
};
static_assert(sizeof(RemoteAudioRingHeader) == 64);
static_assert(std::atomic<uint64_t>::is_always_lock_free);

struct RemoteAudioOutputParameters {
    String role;
    String deviceId;
    uint32_t sampleRate { 0 };
    uint32_t channels { 0 };
    uint32_t slotFrames { 0 };
    uint32_t slotCount { 0 };

    static constexpr uint32_t bytesPerSample = sizeof(float);
    static constexpr uint32_t maximumChannels = 8;
    static constexpr uint32_t minimumSlots = 2;
    static constexpr uint32_t maximumSlots = 16;
    // Web Audio and calls trade some safety against late processes for a shorter path to the speakers.
    bool isLowLatency() const { return role == "webaudio"_s || role == "call"_s; }
    // How far ahead of what is heard the GPU process may hold sound (in its own pipeline and device buffer), in
    // slots. It feeds no further, so the delay the web side reports stays small and its ring buffer can cover it.
    // With every core kept busy, three 10 ms slots played as cleanly as five.
    uint32_t gpuQueueSlots() const { return isLowLatency() ? 3 : 6; }
    // The most that can wait between the web side's ring buffer and the speakers, in slots.
    uint32_t delaySlots() const { return slotCount + gpuQueueSlots(); }

    size_t slotBytes() const { return static_cast<size_t>(slotFrames) * channels * bytesPerSample; }
    size_t memorySize() const { return sizeof(RemoteAudioRingHeader) + slotBytes() * slotCount; }
    // Checked by both processes: the GPU process gets these from the web process.
    bool isValid() const
    {
        return sampleRate >= 8000 && sampleRate <= 384000
            && channels >= 1 && channels <= maximumChannels
            && slotFrames >= 32 && slotFrames <= sampleRate
            && slotCount >= minimumSlots && slotCount <= maximumSlots;
    }
};

// One stream to the GPU process, made by a RemoteAudioOutputChannel. Usable from any thread. If the GPU process
// ends, WebKit opens the stream again in the new one with the same memory, so the ring buffer only sees a pause.
class RemoteAudioOutputStream : public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<RemoteAudioOutputStream> {
public:
    virtual ~RemoteAudioOutputStream() = default;
    virtual std::span<uint8_t> memory() = 0; // a RemoteAudioRingHeader, then the slots
    virtual bool waitForWakeUp(Seconds) = 0; // true when the GPU process took a slot
    virtual bool hasFailed() const = 0; // the GPU process couldn't open the stream
    virtual void setDevice(const String& deviceId) = 0; // play on another output device (empty: the default one)
    virtual void close() = 0;
};

// How many segments wait in shared memory for the GPU process, by sink role. Web Audio and calls keep it short;
// media gets more room, so a web process that runs late now and then doesn't make the GPU process play silence.
uint32_t remoteAudioSlotCountForRole(const String& role);

// The web process's way to the GPU process, set by WebKit (WebProcess/GPU/media/RemoteAudioOutputChannelProxy).
class RemoteAudioOutputChannel : public ThreadSafeRefCounted<RemoteAudioOutputChannel> {
public:
    virtual ~RemoteAudioOutputChannel() = default;
    // Any thread. Null if no stream could be made.
    virtual RefPtr<RemoteAudioOutputStream> open(const RemoteAudioOutputParameters&) = 0;
};

// Main thread. Called once per sink; returns null when sound should stay in this process.
using RemoteAudioOutputChannelFactory = Function<RefPtr<RemoteAudioOutputChannel>()>;
WEBCORE_EXPORT void setRemoteAudioOutputChannelFactory(RemoteAudioOutputChannelFactory&&);

// Main thread. Whether a factory is set, so this process plays through the GPU process.
bool isRemoteAudioOutputEnabled();

// Main thread. A sink that plays through the GPU process, or null when no factory is set (the GPU process itself,
// or GLASS_REMOTE_AUDIO off).
GstElement* /* (transfer floating) */ createRemoteAudioSinkIfEnabled(const String& role, const String& deviceId);

// If `element` is a remote sink, moves it (and its open stream) to `deviceId` and returns true (setSinkId).
bool remoteAudioSinkSetDevice(GstElement*, const String& deviceId);

// Changes the role of the remote sink(s) in `element`, if any, before they start: it picks the buffer sizes.
void remoteAudioSinkSetRole(GstElement*, const String& role);

struct RemoteAudioSinkDelay {
    Seconds queued; // taken by the GPU process and not heard yet
    Seconds total; // everything written to the sink and not heard yet (Web Audio only)
};

// How far behind the speakers are, or nullopt if `element` isn't a remote sink. Any thread.
std::optional<RemoteAudioSinkDelay> remoteAudioSinkDelay(GstElement*);

} // namespace WebCore

#endif // USE(GSTREAMER) && OS(WINDOWS)
