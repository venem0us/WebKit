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

#include <gst/audio/audio.h>
#include <gst/audio/gstaudiobasesink.h>
#include <gst/audio/gstaudioringbuffer.h>
#include <wtf/Condition.h>
#include <wtf/Lock.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/Threading.h>
#include <wtf/glib/WTFGType.h>

using namespace WebCore;

GST_DEBUG_CATEGORY_STATIC(glass_remote_audio_sink_debug);
#define GST_CAT_DEFAULT glass_remote_audio_sink_debug

// How many of the base class's segments wait in shared memory for the GPU process. With GstAudioBaseSink's
// default 10 ms segments, 4 slots let the GPU process run 40 ms ahead of this process; delay() reports them, so
// the clock and lip sync account for them.
static constexpr uint32_t remoteAudioSlotCount = 4;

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
    RefPtr<RemoteAudioOutputChannel> channel;
    String role;
    String deviceId;

    RefPtr<RemoteAudioOutputStream> stream;
    RemoteAudioOutputParameters parameters;
    RefPtr<Thread> thread;
    Lock lock;
    Condition condition;
    bool running WTF_GUARDED_BY_LOCK(lock) { false };
    bool quit WTF_GUARDED_BY_LOCK(lock) { false };
    std::atomic<uint64_t> written { 0 };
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

// The device thread of this ring buffer. While started, keeps the shared slots full; the GPU process signals the
// stream's wake-up each time it takes one.
static void ringBufferThread(GlassRemoteAudioRingBuffer* self)
{
    auto& priv = *self->priv;
    auto* ringBuffer = GST_AUDIO_RING_BUFFER_CAST(self);
    auto& header = ringHeader(priv);
    auto slotDuration = Seconds(static_cast<double>(priv.parameters.slotFrames) / priv.parameters.sampleRate);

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

        uint64_t written = priv.written.load(std::memory_order_relaxed);
        while (written - std::min(written, header.consumed.load(std::memory_order_acquire)) < priv.parameters.slotCount) {
            gint segment;
            guint8* data;
            gint length;
            if (!gst_audio_ring_buffer_prepare_read(ringBuffer, &segment, &data, &length))
                break;
            auto slot = ringSlot(priv, written);
            auto bytes = std::min<size_t>(std::max(length, 0), slot.size());
            memcpySpan(slot.first(bytes), unsafeMakeSpan(data, bytes));
            if (bytes < slot.size())
                zeroSpan(slot.subspan(bytes));
            gst_audio_ring_buffer_clear(ringBuffer, segment);
            gst_audio_ring_buffer_advance(ringBuffer, 1);
            ++written;
            priv.written.store(written, std::memory_order_relaxed);
            header.written.store(written, std::memory_order_release);
        }
        // Wakes when the GPU process takes a slot; the timeout covers a lost wake-up and a stop.
        priv.stream->waitForWakeUp(slotDuration * 2);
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

    if (spec->type != GST_AUDIO_RING_BUFFER_FORMAT_TYPE_RAW || GST_AUDIO_INFO_FORMAT(&spec->info) != GST_AUDIO_FORMAT_F32LE || !priv.channel)
        return FALSE;

    auto bytesPerFrame = GST_AUDIO_INFO_BPF(&spec->info);
    if (bytesPerFrame <= 0 || spec->segsize <= 0 || spec->segsize % bytesPerFrame)
        return FALSE;

    RemoteAudioOutputParameters parameters;
    parameters.role = priv.role;
    parameters.deviceId = priv.deviceId;
    parameters.sampleRate = GST_AUDIO_INFO_RATE(&spec->info);
    parameters.channels = GST_AUDIO_INFO_CHANNELS(&spec->info);
    parameters.slotFrames = spec->segsize / bytesPerFrame;
    parameters.slotCount = remoteAudioSlotCount;
    if (!parameters.isValid()) {
        GST_WARNING_OBJECT(self, "Can't play %u Hz, %u channels, %u frames a segment through the GPU process", parameters.sampleRate, parameters.channels, parameters.slotFrames);
        return FALSE;
    }

    auto stream = priv.channel->open(parameters);
    if (!stream || stream->memory().size() < parameters.memorySize())
        return FALSE;

    ringBuffer->size = static_cast<gsize>(spec->segtotal) * spec->segsize;
    ringBuffer->memory = static_cast<guint8*>(g_malloc(ringBuffer->size));
    gst_audio_format_info_fill_silence(spec->info.finfo, ringBuffer->memory, ringBuffer->size);

    priv.stream = WTF::move(stream);
    priv.parameters = WTF::move(parameters);
    priv.written = 0;
    priv.loggedFailure = false;
    {
        Locker locker { priv.lock };
        priv.running = false;
        priv.quit = false;
    }
    priv.thread = Thread::create("Remote audio sink"_s, [self] {
        ringBufferThread(self);
    }, ThreadType::Audio, Thread::QOS::UserInteractive);

    GST_DEBUG_OBJECT(self, "Playing %u Hz, %u channels through the GPU process, %u slots of %u frames", priv.parameters.sampleRate, priv.parameters.channels, remoteAudioSlotCount, priv.parameters.slotFrames);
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

static void ringBufferClearAll(GstAudioRingBuffer* ringBuffer)
{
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
    uint64_t pending = written - std::min(written, header.consumed.load(std::memory_order_acquire));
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
    RefPtr<RemoteAudioOutputChannel> channel;
    String role;
    String deviceId;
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
    ringBuffer->priv->channel = sinkPriv.channel;
    ringBuffer->priv->role = sinkPriv.role.isolatedCopy();
    ringBuffer->priv->deviceId = sinkPriv.deviceId.isolatedCopy();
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
    sink->priv->channel = WTF::move(channel);
    sink->priv->role = role;
    sink->priv->deviceId = deviceId;
    return GST_ELEMENT_CAST(sink);
}

} // namespace WebCore

#endif // USE(GSTREAMER) && OS(WINDOWS)
