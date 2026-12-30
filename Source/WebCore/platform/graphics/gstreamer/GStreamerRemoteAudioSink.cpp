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

#include "config.h"
#include "GStreamerRemoteAudioSink.h"

#if USE(GSTREAMER) && OS(WINDOWS)

#include "GStreamerCommon.h"
#include <gst/audio/audio.h>
#include <gst/audio/gstaudiobasesink.h>
#include <gst/audio/gstaudioringbuffer.h>
#include <wtf/Condition.h>
#include <wtf/Lock.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/Threading.h>
#include <wtf/Vector.h>
#include <wtf/glib/WTFGType.h>

using namespace WebCore;

GST_DEBUG_CATEGORY_STATIC(glass_remote_audio_sink_debug);
#define GST_CAT_DEFAULT glass_remote_audio_sink_debug

// What the sink and its ring buffer share. The ring buffer is made and acquired on streaming threads, while
// setSinkId arrives on the main thread, so the device and the open stream sit behind a lock.
class RemoteAudioSinkState : public ThreadSafeRefCounted<RemoteAudioSinkState> {
public:
    static Ref<RemoteAudioSinkState> create(Ref<RemoteAudioOutputChannel>&& channel, const String& role, const String& deviceId)
    {
        return adoptRef(*new RemoteAudioSinkState(WTF::move(channel), role, deviceId));
    }

    const Ref<RemoteAudioOutputChannel> channel;

    String role() const
    {
        Locker locker { m_lock };
        return m_role.isolatedCopy();
    }
    void setRole(const String& role)
    {
        Locker locker { m_lock };
        m_role = role.isolatedCopy();
    }
    String deviceId() const
    {
        Locker locker { m_lock };
        return m_deviceId.isolatedCopy();
    }
    void setStream(RefPtr<RemoteAudioOutputStream>&& stream, Seconds slotDuration = 0_s)
    {
        Locker locker { m_lock };
        m_stream = WTF::move(stream);
        m_slotDuration = slotDuration;
        ringBufferDelayInSeconds = 0;
    }

    // What waits in the sink's own ring buffer, as of the last write to it.
    std::atomic<double> ringBufferDelayInSeconds { 0 };

    RemoteAudioSinkDelay delay() const
    {
        Locker locker { m_lock };
        if (!m_stream || m_stream->hasFailed())
            return { };
        // The shared memory can't go away meanwhile: m_stream holds it.
        auto& header = *reinterpret_cast<RemoteAudioRingHeader*>(m_stream->memory().data());
        auto written = header.written.load(std::memory_order_acquire);
        auto slots = std::min<uint64_t>(written - std::min(written, header.consumed.load(std::memory_order_acquire)), RemoteAudioOutputParameters::maximumSlots);
        auto queued = Seconds::fromNanoseconds(std::max<int64_t>(0, header.queuedNanoseconds.load(std::memory_order_relaxed)));
        return { queued, Seconds(ringBufferDelayInSeconds.load()) + m_slotDuration * static_cast<double>(slots) + queued };
    }
    void setDevice(const String& deviceId)
    {
        RefPtr<RemoteAudioOutputStream> stream;
        {
            Locker locker { m_lock };
            m_deviceId = deviceId.isolatedCopy();
            stream = m_stream;
        }
        if (stream)
            stream->setDevice(deviceId);
    }

private:
    RemoteAudioSinkState(Ref<RemoteAudioOutputChannel>&& channel, const String& role, const String& deviceId)
        : channel(WTF::move(channel))
        , m_role(role.isolatedCopy())
        , m_deviceId(deviceId.isolatedCopy())
    {
    }

    mutable Lock m_lock;
    String m_role WTF_GUARDED_BY_LOCK(m_lock);
    String m_deviceId WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<RemoteAudioOutputStream> m_stream WTF_GUARDED_BY_LOCK(m_lock);
    Seconds m_slotDuration WTF_GUARDED_BY_LOCK(m_lock);
};

namespace WebCore {

uint32_t remoteAudioSlotCountForRole(const String& role)
{
    // With GstAudioBaseSink's default 10 ms segments: 20 ms ahead for Web Audio and calls, 120 ms for media and
    // speech. delay() reports what waits here, so the clock and lip sync account for it either way.
    return role == "webaudio"_s || role == "call"_s ? 2 : 12;
}

} // namespace WebCore

// ---- The ring buffer: the base class's segments are copied, in order, into the shared slots. ----

typedef struct _GlassRemoteAudioRingBuffer GlassRemoteAudioRingBuffer;
typedef struct _GlassRemoteAudioRingBufferClass GlassRemoteAudioRingBufferClass;
typedef struct _GlassRemoteAudioRingBufferPrivate GlassRemoteAudioRingBufferPrivate;

struct _GlassRemoteAudioRingBuffer {
    GstAudioRingBuffer parent;
    GlassRemoteAudioRingBufferPrivate* priv;
};

struct _GlassRemoteAudioRingBufferClass {
    GstAudioRingBufferClass parentClass;
};

struct _GlassRemoteAudioRingBufferPrivate {
    RefPtr<RemoteAudioSinkState> state;

    RefPtr<RemoteAudioOutputStream> stream;
    RemoteAudioOutputParameters parameters;
    RefPtr<Thread> thread;
    Lock lock;
    Condition condition;
    bool running WTF_GUARDED_BY_LOCK(lock) { false };
    bool quit WTF_GUARDED_BY_LOCK(lock) { false };
    std::atomic<uint64_t> written { 0 };
    // Web Audio: where the last write to the ring buffer ended, in frames from its segment base.
    std::atomic<uint64_t> committedFrames { 0 };
    bool waitsForWriter { false }; // set before the thread starts
    bool loggedFailure { false };
};

GType glass_remote_audio_ring_buffer_get_type(void);
WEBKIT_DEFINE_TYPE(GlassRemoteAudioRingBuffer, glass_remote_audio_ring_buffer, GST_TYPE_AUDIO_RING_BUFFER)

static RemoteAudioRingHeader& ringHeader(GlassRemoteAudioRingBufferPrivate& priv)
{
    return *reinterpret_cast<RemoteAudioRingHeader*>(priv.stream->memory().data());
}

static std::span<uint8_t> ringSlot(GlassRemoteAudioRingBufferPrivate& priv, uint64_t index)
{
    auto slotBytes = priv.parameters.slotBytes();
    return priv.stream->memory().subspan(sizeof(RemoteAudioRingHeader) + (index % priv.parameters.slotCount) * slotBytes, slotBytes);
}

// Web Audio's sound is placed by the system clock, while this ring buffer is emptied at the speed of the audio device.
// Whatever is written behind the read position is dropped, and once the reader has passed the writer (a slow page, a
// device clock that runs a little fast) nothing brings them together again: the page stays silent. So the reader waits
// here instead. The GPU process plays silence meanwhile, and the sound goes on, that much later.
static bool isAheadOfWriter(GlassRemoteAudioRingBufferPrivate& priv, GstAudioRingBuffer* ringBuffer)
{
    // A writer that waits for room has filled everything up to the read position, and needs it to move.
    if (!priv.waitsForWriter || g_atomic_int_get(&ringBuffer->waiting))
        return false;
    auto segment = gst_audio_ring_buffer_get_segdone(ringBuffer) - gst_audio_ring_buffer_get_segbase(ringBuffer);
    return (segment + 1) * ringBuffer->samples_per_seg > priv.committedFrames.load(std::memory_order_acquire);
}

// Sound that waits in the ring buffer without ever being needed is only delay. It builds up while the device is still
// opening, while the GPU process restarts and when the page stalls, and since the writer keeps the ring buffer full from
// then on, it never goes away by itself. So look at the fewest frames that were left over webAudioSurplusCheckDuration:
// whatever is above webAudioReserve wasn't needed to ride out a late page, and is skipped.
static constexpr Seconds webAudioReserve = 20_ms;
static constexpr Seconds webAudioSurplusCheckDuration = 5_s;
static constexpr size_t webAudioCrossFadeFrames = 128;

class WebAudioSurplus {
public:
    WebAudioSurplus(uint32_t sampleRate, uint32_t segmentFrames)
        : m_segmentFrames(segmentFrames)
        , m_reserveFrames(webAudioReserve.seconds() * sampleRate)
        , m_checkFrames(webAudioSurplusCheckDuration.seconds() * sampleRate)
    {
    }

    void ranDry() { m_fewestFramesLeft = 0; }

    // To call after each segment read, with what is left behind it. Returns how many whole segments to skip now.
    unsigned segmentsToSkip(uint64_t framesLeft)
    {
        m_fewestFramesLeft = std::min(m_fewestFramesLeft, framesLeft);
        m_framesSinceCheck += m_segmentFrames;
        if (m_framesSinceCheck < m_checkFrames)
            return 0;
        m_framesSinceCheck = 0;
        auto fewest = std::exchange(m_fewestFramesLeft, std::numeric_limits<uint64_t>::max());
        return fewest > m_reserveFrames ? (fewest - m_reserveFrames) / m_segmentFrames : 0;
    }

private:
    const uint64_t m_segmentFrames;
    const uint64_t m_reserveFrames;
    const uint64_t m_checkFrames;
    uint64_t m_framesSinceCheck { 0 };
    uint64_t m_fewestFramesLeft { std::numeric_limits<uint64_t>::max() };
};

// What was written to the ring buffer and not read yet. Web Audio only.
static uint64_t framesLeftToRead(GlassRemoteAudioRingBufferPrivate& priv, GstAudioRingBuffer* ringBuffer)
{
    uint64_t read = (gst_audio_ring_buffer_get_segdone(ringBuffer) - gst_audio_ring_buffer_get_segbase(ringBuffer)) * ringBuffer->samples_per_seg;
    uint64_t committed = priv.committedFrames.load(std::memory_order_acquire);
    return committed - std::min(committed, read);
}

// Fades from the sound that was due into the sound after a skip, so that it doesn't click.
static void crossFade(std::span<const float> due, std::span<float> output, unsigned channels)
{
    size_t frames = std::min({ due.size(), output.size(), webAudioCrossFadeFrames * channels }) / channels;
    for (size_t frame = 0; frame < frames; ++frame) {
        float progress = static_cast<float>(frame + 1) / (frames + 1);
        for (size_t i = frame * channels; i < (frame + 1) * channels; ++i)
            output[i] = due[i] + (output[i] - due[i]) * progress;
    }
}

// The device thread of this ring buffer. While started, keeps the shared slots full; the GPU process signals the
// stream's wake-up each time it takes one.
static void ringBufferThread(GlassRemoteAudioRingBuffer* self)
{
    auto& priv = *self->priv;
    auto* ringBuffer = GST_AUDIO_RING_BUFFER_CAST(self);
    auto& header = ringHeader(priv);
    auto slotDuration = Seconds(static_cast<double>(priv.parameters.slotFrames) / priv.parameters.sampleRate);
    WebAudioSurplus surplus { priv.parameters.sampleRate, priv.parameters.slotFrames };
    unsigned segmentsToSkip = 0;
    Vector<float> soundBeforeSkip;

    while (true) {
        {
            Locker locker { priv.lock };
            while (!priv.running && !priv.quit)
                priv.condition.wait(priv.lock);
            if (priv.quit)
                return;
        }

        if (priv.stream->hasFailed()) {
            // The GPU process couldn't play this stream. Use the samples up at their own pace, so playback goes on
            // in silence instead of stalling the pipeline (as the WASAPI sink's continue-on-error does).
            if (!priv.loggedFailure) {
                GST_WARNING_OBJECT(self, "The GPU process couldn't open this stream; playing silently");
                priv.loggedFailure = true;
            }
            gint segment;
            guint8* data;
            gint length;
            if (gst_audio_ring_buffer_prepare_read(ringBuffer, &segment, &data, &length)) {
                gst_audio_ring_buffer_clear(ringBuffer, segment);
                gst_audio_ring_buffer_advance(ringBuffer, 1);
            }
            sleep(slotDuration);
            continue;
        }

        // Checked before each slot: a flush pauses first, and a slot handed over after it would count as new sound.
        auto isRunning = [&priv] {
            Locker locker { priv.lock };
            return priv.running;
        };
        uint64_t written = priv.written.load(std::memory_order_relaxed);
        bool isWaitingForWriter = false;
        while (written - std::min(written, header.consumed.load(std::memory_order_acquire)) < priv.parameters.slotCount && isRunning()) {
            if (isAheadOfWriter(priv, ringBuffer)) {
                isWaitingForWriter = true;
                surplus.ranDry();
                break;
            }
            gint segment;
            guint8* data;
            gint length;
            if (!gst_audio_ring_buffer_prepare_read(ringBuffer, &segment, &data, &length))
                break;
            // A flush may have emptied the ring buffer since the surplus was found: look again before skipping it.
            auto skip = std::exchange(segmentsToSkip, 0);
            bool isSkipping = skip && framesLeftToRead(priv, ringBuffer) >= static_cast<uint64_t>(skip + 1) * priv.parameters.slotFrames;
            if (isSkipping) {
                GST_DEBUG_OBJECT(self, "Skipping %u segments that only added delay", skip);
                auto due = unsafeMakeSpan(reinterpret_cast<const float*>(data), std::max(length, 0) / sizeof(float));
                soundBeforeSkip = Vector<float>(due.first(std::min<size_t>(due.size(), webAudioCrossFadeFrames * priv.parameters.channels)));
                for (unsigned i = 0; i < skip; ++i) {
                    gst_audio_ring_buffer_clear(ringBuffer, segment + i);
                    gst_audio_ring_buffer_advance(ringBuffer, 1);
                }
                if (!gst_audio_ring_buffer_prepare_read(ringBuffer, &segment, &data, &length))
                    break;
            }
            auto slot = ringSlot(priv, written);
            auto bytes = std::min<size_t>(std::max(length, 0), slot.size());
            memcpySpan(slot.first(bytes), unsafeMakeSpan(data, bytes));
            if (bytes < slot.size())
                zeroSpan(slot.subspan(bytes));
            if (isSkipping)
                crossFade(soundBeforeSkip.span(), unsafeMakeSpan(reinterpret_cast<float*>(slot.data()), slot.size() / sizeof(float)), priv.parameters.channels);
            gst_audio_ring_buffer_clear(ringBuffer, segment);
            gst_audio_ring_buffer_advance(ringBuffer, 1);
            ++written;
            priv.written.store(written, std::memory_order_relaxed);
            header.written.store(written, std::memory_order_release);
            if (priv.waitsForWriter)
                segmentsToSkip = surplus.segmentsToSkip(framesLeftToRead(priv, ringBuffer));
        }
        // Wakes when the GPU process takes a slot; the timeout covers a lost wake-up and a stop. New sound from the
        // writer doesn't wake it, so look again soon when that is what's missing.
        priv.stream->waitForWakeUp(isWaitingForWriter ? slotDuration / 4 : slotDuration * 2);
    }
}

static void remoteAudioRequestFlush(GlassRemoteAudioRingBufferPrivate& priv)
{
    if (priv.stream)
        ringHeader(priv).flushTo.store(priv.written.load(std::memory_order_relaxed), std::memory_order_release);
}

static gboolean ringBufferAcquire(GstAudioRingBuffer* ringBuffer, GstAudioRingBufferSpec* spec)
{
    auto* self = reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer);
    auto& priv = *self->priv;

    if (spec->type != GST_AUDIO_RING_BUFFER_FORMAT_TYPE_RAW || GST_AUDIO_INFO_FORMAT(&spec->info) != GST_AUDIO_FORMAT_F32LE || !priv.state)
        return FALSE;

    auto bytesPerFrame = GST_AUDIO_INFO_BPF(&spec->info);
    if (bytesPerFrame <= 0 || spec->segsize <= 0 || spec->segsize % bytesPerFrame)
        return FALSE;

    RemoteAudioOutputParameters parameters;
    parameters.role = priv.state->role();
    parameters.deviceId = priv.state->deviceId();
    parameters.sampleRate = GST_AUDIO_INFO_RATE(&spec->info);
    parameters.channels = GST_AUDIO_INFO_CHANNELS(&spec->info);
    parameters.slotFrames = spec->segsize / bytesPerFrame;
    parameters.slotCount = remoteAudioSlotCountForRole(parameters.role);
    if (!parameters.isValid()) {
        GST_WARNING_OBJECT(self, "Can't play %u Hz, %u channels, %u frames a segment through the GPU process", parameters.sampleRate, parameters.channels, parameters.slotFrames);
        return FALSE;
    }

    // The sink writes each sample at (its clock + delay), and delay() counts the slots plus what the GPU process
    // holds. Writes that land before what has been handed over are dropped, so the ring buffer must be longer than
    // that delay: Web Audio asks for 50 ms, less than its slots plus the GPU process's queue, and its sound was
    // all dropped. A longer ring doesn't add latency then: the sink still writes at clock + delay.
    auto neededSegments = static_cast<gint>(parameters.delaySlots() + 2);
    if (spec->segtotal < neededSegments)
        spec->segtotal = neededSegments;
    // Calls play without a clock (sync=false): new sound is appended to what waits, so a backlog stays. This limits it,
    // and leaves room for sound that arrives in bursts.
    if (parameters.role == "call"_s)
        spec->segtotal = static_cast<gint>(parameters.slotCount + 7);
    // What a live pipeline (Web Audio, calls) waits before playing: that delay and one segment to be in time. Left
    // unset, it is the whole ring buffer.
    spec->seglatency = static_cast<gint>(parameters.delaySlots() + 1);
    // Web Audio never runs on this sink's clock (see createRemoteAudioSinkIfEnabled), so nothing takes delay() off
    // again: what the GPU process holds came on top of a wait that already included it. And after a slow start the
    // ring buffer stays full, so its whole length is delay. The slots are filled as soon as playback starts, so sound
    // has to be written further ahead than those; two segments more leave time for a page that renders late.
    bool isWebAudio = parameters.role == "webaudio"_s;
    if (isWebAudio) {
        spec->seglatency = static_cast<gint>(parameters.slotCount + 2);
        spec->segtotal = spec->seglatency + 2;
    }

    auto stream = priv.state->channel->open(parameters);
    if (!stream || stream->memory().size() < parameters.memorySize())
        return FALSE;
    priv.state->setStream(stream.copyRef(), Seconds(static_cast<double>(parameters.slotFrames) / parameters.sampleRate));

    ringBuffer->size = static_cast<gsize>(spec->segtotal) * spec->segsize;
    ringBuffer->memory = static_cast<guint8*>(g_malloc(ringBuffer->size));
    gst_audio_format_info_fill_silence(spec->info.finfo, ringBuffer->memory, ringBuffer->size);

    priv.stream = WTF::move(stream);
    priv.parameters = WTF::move(parameters);
    priv.written = 0;
    priv.committedFrames = 0;
    priv.waitsForWriter = isWebAudio;
    priv.loggedFailure = false;
    {
        Locker locker { priv.lock };
        priv.running = false;
        priv.quit = false;
    }
    priv.thread = Thread::create("Remote audio sink"_s, [self] {
        ringBufferThread(self);
    }, ThreadType::Audio, Thread::QOS::UserInteractive);

    GST_DEBUG_OBJECT(self, "Playing %u Hz, %u channels through the GPU process, %u slots of %u frames (%s, device '%s')", priv.parameters.sampleRate, priv.parameters.channels, priv.parameters.slotCount, priv.parameters.slotFrames,
        makeUTF8CString(priv.parameters.role).legacyCStringPointer(), makeUTF8CString(priv.parameters.deviceId).legacyCStringPointer());
    return TRUE;
}

static gboolean ringBufferRelease(GstAudioRingBuffer* ringBuffer)
{
    auto* self = reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer);
    auto& priv = *self->priv;

    {
        Locker locker { priv.lock };
        priv.quit = true;
        priv.condition.notifyAll();
    }
    if (auto thread = std::exchange(priv.thread, nullptr))
        thread->waitForCompletion();
    if (priv.state)
        priv.state->setStream(nullptr);
    if (auto stream = std::exchange(priv.stream, nullptr))
        stream->close();

    g_free(ringBuffer->memory);
    ringBuffer->memory = nullptr;
    ringBuffer->size = 0;
    return TRUE;
}

static void setRunning(GlassRemoteAudioRingBuffer* self, bool running)
{
    Locker locker { self->priv->lock };
    self->priv->running = running;
    self->priv->condition.notifyAll();
}

static gboolean ringBufferStart(GstAudioRingBuffer* ringBuffer)
{
    setRunning(reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer), true);
    return TRUE;
}

static gboolean ringBufferPause(GstAudioRingBuffer* ringBuffer)
{
    // What's already in the slots plays out (up to slotCount segments); nothing more is sent until resumed.
    setRunning(reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer), false);
    return TRUE;
}

static gboolean ringBufferStop(GstAudioRingBuffer* ringBuffer)
{
    auto* self = reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer);
    setRunning(self, false);
    remoteAudioRequestFlush(*self->priv);
    return TRUE;
}

static guint ringBufferCommit(GstAudioRingBuffer* ringBuffer, guint64* sample, guint8* data, gint inSamples, gint outSamples, gint* accumulator)
{
    auto written = GST_AUDIO_RING_BUFFER_CLASS(glass_remote_audio_ring_buffer_parent_class)->commit(ringBuffer, sample, data, inSamples, outSamples, accumulator);
    auto& priv = *reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer)->priv;
    if (!priv.waitsForWriter)
        return written;

    priv.committedFrames.store(*sample, std::memory_order_release);
    auto readFrames = (gst_audio_ring_buffer_get_segdone(ringBuffer) - gst_audio_ring_buffer_get_segbase(ringBuffer)) * ringBuffer->samples_per_seg;
    if (auto rate = GST_AUDIO_INFO_RATE(&ringBuffer->spec.info); rate > 0 && priv.state)
        priv.state->ringBufferDelayInSeconds = static_cast<double>(*sample - std::min<uint64_t>(*sample, readFrames)) / rate;
    return written;
}

static void ringBufferClearAll(GstAudioRingBuffer* ringBuffer)
{
    // The positions start again (gst_audio_ring_buffer_set_sample) or what was written is gone (a flush).
    reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer)->priv->committedFrames = 0;
    GST_AUDIO_RING_BUFFER_CLASS(glass_remote_audio_ring_buffer_parent_class)->clear_all(ringBuffer);
    remoteAudioRequestFlush(*reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer)->priv);
}

static guint ringBufferDelay(GstAudioRingBuffer* ringBuffer)
{
    auto& priv = *reinterpret_cast<GlassRemoteAudioRingBuffer*>(ringBuffer)->priv;
    if (!priv.stream || priv.stream->hasFailed())
        return 0;

    // Frames handed over but not heard yet: the slots the GPU process hasn't taken, plus what it has queued.
    auto& header = ringHeader(priv);
    uint64_t written = priv.written.load(std::memory_order_relaxed);
    // Nothing handed over since the last flush: what still waits was thrown away, and the next sound is due at the
    // ring buffer's position. Counting the old sound here put the clock behind that position, and the first 190 ms
    // after every seek or loop came too late and was dropped. Once new sound is handed over, the clock stands still
    // until the GPU process has played what it holds (a GstClock never goes back).
    uint64_t flushedTo = header.flushTo.load(std::memory_order_relaxed);
    if (written <= flushedTo)
        return 0;
    uint64_t pending = written - std::min(written, std::max(flushedTo, header.consumed.load(std::memory_order_acquire)));
    uint64_t frames = pending * priv.parameters.slotFrames;
    int64_t queued = header.queuedNanoseconds.load(std::memory_order_relaxed);
    if (queued > 0)
        frames += gst_util_uint64_scale(queued, priv.parameters.sampleRate, GST_SECOND);
    return static_cast<guint>(std::min<uint64_t>(frames, G_MAXUINT));
}

static void glass_remote_audio_ring_buffer_class_init(GlassRemoteAudioRingBufferClass* klass)
{
    auto* ringBufferClass = GST_AUDIO_RING_BUFFER_CLASS(klass);
    ringBufferClass->acquire = GST_DEBUG_FUNCPTR(ringBufferAcquire);
    ringBufferClass->release = GST_DEBUG_FUNCPTR(ringBufferRelease);
    ringBufferClass->start = GST_DEBUG_FUNCPTR(ringBufferStart);
    ringBufferClass->resume = GST_DEBUG_FUNCPTR(ringBufferStart);
    ringBufferClass->pause = GST_DEBUG_FUNCPTR(ringBufferPause);
    ringBufferClass->stop = GST_DEBUG_FUNCPTR(ringBufferStop);
    ringBufferClass->commit = GST_DEBUG_FUNCPTR(ringBufferCommit);
    ringBufferClass->clear_all = GST_DEBUG_FUNCPTR(ringBufferClearAll);
    ringBufferClass->delay = GST_DEBUG_FUNCPTR(ringBufferDelay);
}

// ---- The sink: a GstAudioBaseSink with the ring buffer above, so clock and sync come from the base class. ----

typedef struct _GlassRemoteAudioSink GlassRemoteAudioSink;
typedef struct _GlassRemoteAudioSinkClass GlassRemoteAudioSinkClass;
typedef struct _GlassRemoteAudioSinkPrivate GlassRemoteAudioSinkPrivate;

struct _GlassRemoteAudioSink {
    GstAudioBaseSink parent;
    GlassRemoteAudioSinkPrivate* priv;
};

struct _GlassRemoteAudioSinkClass {
    GstAudioBaseSinkClass parentClass;
};

struct _GlassRemoteAudioSinkPrivate {
    RefPtr<RemoteAudioSinkState> state;
};

GType glass_remote_audio_sink_get_type(void);
WEBKIT_DEFINE_TYPE_WITH_CODE(GlassRemoteAudioSink, glass_remote_audio_sink, GST_TYPE_AUDIO_BASE_SINK,
    GST_DEBUG_CATEGORY_INIT(glass_remote_audio_sink_debug, "glassremoteaudiosink", 0, "Glass audio sink that plays through the GPU process"))

static GstStaticPadTemplate remoteAudioSinkTemplate = GST_STATIC_PAD_TEMPLATE("sink", GST_PAD_SINK, GST_PAD_ALWAYS,
    GST_STATIC_CAPS("audio/x-raw, format = (string) F32LE, layout = (string) interleaved, rate = (int) [ 8000, 384000 ], channels = (int) [ 1, 8 ]"));

static GstAudioRingBuffer* sinkCreateRingBuffer(GstAudioBaseSink* baseSink)
{
    auto& sinkPriv = *reinterpret_cast<GlassRemoteAudioSink*>(baseSink)->priv;
    auto* ringBuffer = reinterpret_cast<GlassRemoteAudioRingBuffer*>(g_object_new(glass_remote_audio_ring_buffer_get_type(), nullptr));
    ringBuffer->priv->state = sinkPriv.state;
    return GST_AUDIO_RING_BUFFER_CAST(ringBuffer);
}

static void glass_remote_audio_sink_class_init(GlassRemoteAudioSinkClass* klass)
{
    auto* elementClass = GST_ELEMENT_CLASS(klass);
    gst_element_class_add_static_pad_template(elementClass, &remoteAudioSinkTemplate);
    gst_element_class_set_static_metadata(elementClass, "Glass remote audio sink", "Sink/Audio",
        "Plays audio through Glass's GPU process", "Glass");
    GST_AUDIO_BASE_SINK_CLASS(klass)->create_ringbuffer = GST_DEBUG_FUNCPTR(sinkCreateRingBuffer);
}

namespace WebCore {

static RemoteAudioOutputChannelFactory& channelFactory()
{
    static NeverDestroyed<RemoteAudioOutputChannelFactory> factory;
    return factory;
}

void setRemoteAudioOutputChannelFactory(RemoteAudioOutputChannelFactory&& factory)
{
    ASSERT(isMainThread());
    channelFactory() = WTF::move(factory);
}

bool isRemoteAudioOutputEnabled()
{
    ASSERT(isMainThread());
    return !!channelFactory();
}

GstElement* createRemoteAudioSinkIfEnabled(const String& role, const String& deviceId)
{
    ASSERT(isMainThread());
    auto& factory = channelFactory();
    if (!factory)
        return nullptr;
    auto channel = factory();
    if (!channel)
        return nullptr;

    auto* sink = reinterpret_cast<GlassRemoteAudioSink*>(g_object_new(glass_remote_audio_sink_get_type(), nullptr));
    sink->priv->state = RemoteAudioSinkState::create(channel.releaseNonNull(), role, deviceId);
    // Web Audio's pipeline is started before its sink has a format, so it takes the system clock. Make sure of that:
    // the sink's ring buffer is too short for its own clock, which runs behind by everything delay() counts.
    if (role == "webaudio"_s)
        g_object_set(sink, "provide-clock", FALSE, nullptr);
    return GST_ELEMENT_CAST(sink);
}

void remoteAudioSinkSetRole(GstElement* element, const String& role)
{
    if (!element)
        return;
    if (GST_IS_BIN(element)) {
        for (auto* sink : GstIteratorAdaptor<GstElement>(gst_bin_iterate_sinks(GST_BIN_CAST(element))))
            remoteAudioSinkSetRole(sink, role);
        return;
    }
    if (!G_TYPE_CHECK_INSTANCE_TYPE(element, glass_remote_audio_sink_get_type()))
        return;
    // Read when the ring buffer is acquired, which happens once the sink gets its format.
    if (auto& state = reinterpret_cast<GlassRemoteAudioSink*>(element)->priv->state)
        state->setRole(role);
}

bool remoteAudioSinkSetDevice(GstElement* element, const String& deviceId)
{
    if (!element || !G_TYPE_CHECK_INSTANCE_TYPE(element, glass_remote_audio_sink_get_type()))
        return false;
    auto& state = reinterpret_cast<GlassRemoteAudioSink*>(element)->priv->state;
    if (!state)
        return false;
    GST_DEBUG_OBJECT(element, "Output device: '%s'", makeUTF8CString(deviceId).legacyCStringPointer());
    // The next stream opens on it too (a format change re-acquires the ring buffer).
    state->setDevice(deviceId);
    return true;
}

std::optional<RemoteAudioSinkDelay> remoteAudioSinkDelay(GstElement* element)
{
    if (!element || !G_TYPE_CHECK_INSTANCE_TYPE(element, glass_remote_audio_sink_get_type()))
        return std::nullopt;
    auto& state = reinterpret_cast<GlassRemoteAudioSink*>(element)->priv->state;
    if (!state)
        return std::nullopt;
    return state->delay();
}

} // namespace WebCore

#endif // USE(GSTREAMER) && OS(WINDOWS)
