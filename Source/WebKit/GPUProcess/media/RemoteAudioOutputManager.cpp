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
#include "RemoteAudioOutputManager.h"

#if ENABLE(GPU_PROCESS) && PLATFORM(WIN) && USE(GSTREAMER)

#include "GPUConnectionToWebProcess.h"
#include "Logging.h"
#include "RemoteAudioOutputManagerMessages.h"
#include <WebCore/GStreamerCommon.h>
#include <WebCore/GStreamerRemoteAudioSink.h>
#include <gst/app/gstappsrc.h>
#include <gst/audio/audio.h>
#include <gst/audio/gstaudiobasesink.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/Threading.h>
#include <wtf/win/Win32Handle.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

#define MESSAGE_CHECK(assertion, message) MESSAGE_CHECK_WITH_MESSAGE_BASE(assertion, &connection->connection(), message)
#define MESSAGE_CHECK_COMPLETION(assertion, completion) MESSAGE_CHECK_COMPLETION_BASE(assertion, connection->connection(), completion)

namespace WebKit {
using namespace WebCore;

// One stream: a feeder thread takes the web process's slots in order and pushes them into the pipeline. appsrc
// blocks once it holds two slots, so the thread runs at the audio device's pace. When the web process has nothing
// ready, the thread pushes a slot of silence instead, which keeps the device and the clock running, the way a
// device ring buffer plays silence.
class RemoteAudioOutput {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(RemoteAudioOutput);
    WTF_MAKE_NONCOPYABLE(RemoteAudioOutput);
public:
    static std::unique_ptr<RemoteAudioOutput> create(const RemoteAudioOutputParameters& parameters, Ref<SharedMemory>&& memory, IPC::Semaphore&& wakeUp)
    {
        auto output = std::unique_ptr<RemoteAudioOutput>(new RemoteAudioOutput(parameters, WTF::move(memory), WTF::move(wakeUp)));
        if (!output->start())
            return nullptr;
        return output;
    }

    // setSinkId: the same stream (memory, wake-up, position) played by a new pipeline on another device. Falls back
    // to the default device if that one can't be opened, so the web process's clock keeps going.
    static std::unique_ptr<RemoteAudioOutput> moveToDevice(std::unique_ptr<RemoteAudioOutput>&& old, String&& deviceId)
    {
        old->stop();
        auto parameters = old->m_parameters;
        Ref memory = old->m_memory;
        auto wakeUp = WTF::move(old->m_wakeUp);
        old = nullptr;

        parameters.deviceId = WTF::move(deviceId);
        auto output = std::unique_ptr<RemoteAudioOutput>(new RemoteAudioOutput(parameters, memory.copyRef(), WTF::move(wakeUp)));
        if (output->start())
            return output;
        if (parameters.deviceId.isEmpty())
            return nullptr;
        RELEASE_LOG_ERROR(Media, "RemoteAudioOutput: couldn't play on the chosen output device; using the default one");
        output->stop();
        wakeUp = WTF::move(output->m_wakeUp);
        output = nullptr;
        parameters.deviceId = { };
        return create(parameters, WTF::move(memory), WTF::move(wakeUp));
    }

    ~RemoteAudioOutput()
    {
        stop();
    }

private:
    RemoteAudioOutput(const RemoteAudioOutputParameters& parameters, Ref<SharedMemory>&& memory, IPC::Semaphore&& wakeUp)
        : m_parameters(parameters)
        , m_memory(WTF::move(memory))
        , m_wakeUp(WTF::move(wakeUp))
    {
    }

    RemoteAudioRingHeader& header() { return *reinterpret_cast<RemoteAudioRingHeader*>(m_memory->mutableSpan().data()); }
    std::span<const uint8_t> slot(uint64_t index)
    {
        auto slotBytes = m_parameters.slotBytes();
        return m_memory->span().subspan(sizeof(RemoteAudioRingHeader) + (index % m_parameters.slotCount) * slotBytes, slotBytes);
    }

    void stop()
    {
        m_quit = true;
        // Unblocks a push waiting for room, then the thread sees m_quit.
        if (m_pipeline)
            gst_element_set_state(m_pipeline.get(), GST_STATE_NULL);
        if (auto thread = std::exchange(m_thread, nullptr))
            thread->waitForCompletion();
        m_appSource = nullptr;
        m_pipeline = nullptr;
    }

    // Never the remote sink: no channel factory is set in this process.
    GstElement* createSink()
    {
        GstElement* sink = nullptr;
#if ENABLE(MEDIA_STREAM)
        if (!m_parameters.deviceId.isEmpty()) {
            // The web process names devices by the same persistent IDs this process lists.
            auto [resolvedId, device] = gstResolveAudioOutputDevice(m_parameters.deviceId);
            if (device)
                sink = createPlatformAudioSink(m_parameters.role, resolvedId, device);
            if (!sink)
                RELEASE_LOG_ERROR(Media, "RemoteAudioOutput: the chosen output device isn't there; using the default one");
        }
#endif
        if (!sink)
            sink = createPlatformAudioSink(m_parameters.role);
        if (!sink)
            return nullptr;

        // As the web process's own sinks do: Web Audio keeps a short device buffer (AudioDestinationGStreamer's
        // 50 ms), and WASAPI errors don't stop the stream (createAutoAudioSink sets that on its own child).
        bool webAudio = m_parameters.role == "webaudio"_s;
        auto configure = [](GObject* object, bool webAudio) {
            if (webAudio && GST_IS_AUDIO_BASE_SINK(object))
                g_object_set(object, "buffer-time", static_cast<gint64>(50000), nullptr);
            if (g_object_class_find_property(G_OBJECT_GET_CLASS(object), "continue-on-error"))
                g_object_set(object, "continue-on-error", TRUE, nullptr);
        };
        if (GST_IS_BIN(sink)) {
            g_signal_connect(sink, "child-added", G_CALLBACK(+[](GstChildProxy*, GObject* object, gchar*, gpointer webAudio) {
                if (GST_IS_AUDIO_BASE_SINK(object) && webAudio)
                    g_object_set(object, "buffer-time", static_cast<gint64>(50000), nullptr);
            }), GINT_TO_POINTER(webAudio));
        } else
            configure(G_OBJECT(sink), webAudio);
        return sink;
    }

    bool start()
    {
        if (!ensureGStreamerInitialized())
            return false;

        // A stream opened again (GPU process restart, other device) carries on from where the last one stopped.
        auto& ring = header();
        m_consumed = std::min(ring.consumed.load(std::memory_order_acquire), ring.written.load(std::memory_order_acquire));
        m_quit = false;

        m_pipeline = gst_pipeline_new("remote-audio-output");
        m_appSource = makeGStreamerElement("appsrc"_s);
        auto* converter = makeGStreamerElement("audioconvert"_s);
        auto* resampler = makeGStreamerElement("audioresample"_s);
        auto* sink = createSink();
        if (!m_pipeline || !m_appSource || !converter || !resampler || !sink)
            return false;

        auto caps = adoptGRef(gst_caps_new_simple("audio/x-raw", "format", G_TYPE_STRING, "F32LE", "layout", G_TYPE_STRING, "interleaved",
            "rate", G_TYPE_INT, static_cast<int>(m_parameters.sampleRate), "channels", G_TYPE_INT, static_cast<int>(m_parameters.channels),
            "channel-mask", GST_TYPE_BITMASK, gst_audio_channel_get_fallback_mask(m_parameters.channels), nullptr));
        g_object_set(m_appSource.get(), "caps", caps.get(), "format", GST_FORMAT_TIME, "block", TRUE,
            "max-bytes", static_cast<guint64>(m_parameters.slotBytes() * 2), "emit-signals", FALSE, nullptr);

        gst_bin_add_many(GST_BIN_CAST(m_pipeline.get()), m_appSource.get(), converter, resampler, sink, nullptr);
        if (!gst_element_link_many(m_appSource.get(), converter, resampler, sink, nullptr))
            return false;
        if (gst_element_set_state(m_pipeline.get(), GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
            return false;

        m_thread = Thread::create("Remote audio output"_s, [this] {
            feed();
        }, ThreadType::Audio, Thread::QOS::UserInteractive);
        return true;
    }

    void tookSlot()
    {
        header().consumed.store(m_consumed, std::memory_order_release);
        m_wakeUp.signal();
    }

    // The device sink's ring buffer, or null. Referenced under the sink's lock: stop() takes it away meanwhile.
    GRefPtr<GstObject> deviceRingBuffer()
    {
        GRefPtr<GstElement> sink;
        GstIterator* iterator = gst_bin_iterate_recurse(GST_BIN_CAST(m_pipeline.get()));
        GValue item = G_VALUE_INIT;
        while (!sink && gst_iterator_next(iterator, &item) == GST_ITERATOR_OK) {
            auto* element = GST_ELEMENT(g_value_get_object(&item));
            if (GST_IS_AUDIO_BASE_SINK(element))
                sink = element;
            g_value_reset(&item);
        }
        g_value_unset(&item);
        gst_iterator_free(iterator);
        if (!sink)
            return nullptr;
        auto locker = GstObjectLocker(sink.get());
        auto* ringBuffer = GST_AUDIO_BASE_SINK(sink.get())->ringbuffer;
        return ringBuffer ? GST_OBJECT_CAST(ringBuffer) : nullptr;
    }

    // Starts the device sink's ring buffer; false until the pipeline is PLAYING (the ring buffer refuses before).
    bool startDeviceRingBuffer()
    {
        auto ringBuffer = deviceRingBuffer();
        return ringBuffer && gst_audio_ring_buffer_start(GST_AUDIO_RING_BUFFER_CAST(ringBuffer.get()));
    }

    // Where the next slot has to go to be heard as soon as possible, in frames pushed: behind what the device already
    // took and the one ring buffer segment it may be taking now. Never further than `pushedFrames`. A slot pushed there
    // with the discont flag replaces what the ring buffer still holds from that point on.
    uint64_t earliestFrame(uint64_t pushedFrames)
    {
        auto ringBuffer = deviceRingBuffer();
        gint64 heard = 0;
        if (!ringBuffer || !gst_element_query_position(m_pipeline.get(), GST_FORMAT_TIME, &heard) || heard <= 0)
            return pushedFrames;
        auto* deviceRing = GST_AUDIO_RING_BUFFER_CAST(ringBuffer.get());
        auto deviceRate = GST_AUDIO_INFO_RATE(&deviceRing->spec.info);
        if (!gst_audio_ring_buffer_is_acquired(deviceRing) || deviceRate <= 0 || deviceRing->samples_per_seg <= 0)
            return pushedFrames;
        uint64_t deviceFrames = static_cast<uint64_t>(gst_audio_ring_buffer_delay(deviceRing)) + deviceRing->samples_per_seg;
        auto earliest = static_cast<uint64_t>(heard) + gst_util_uint64_scale(deviceFrames, GST_SECOND, deviceRate);
        return std::min<uint64_t>(pushedFrames, gst_util_uint64_scale_ceil(earliest, m_parameters.sampleRate, GST_SECOND));
    }

    // A pause of the feeder. Not WTF::sleep(): on Windows it waits whole milliseconds and spins for the rest, up to
    // 1 ms of CPU each time, and this runs a few hundred times a second for every stream.
    static void waitFor(HANDLE timer, Seconds duration)
    {
        LARGE_INTEGER due;
        due.QuadPart = -std::max<LONGLONG>(1, static_cast<LONGLONG>(duration.microseconds() * 10));
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE))
            WaitForSingleObject(timer, INFINITE);
        else
            Sleep(std::max<DWORD>(1, static_cast<DWORD>(duration.milliseconds())));
    }

    void feed()
    {
        // High resolution needs Windows 10 1803; an ordinary timer is only less exact.
        HANDLE timerHandle = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!timerHandle)
            timerHandle = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        auto timer = Win32Handle::adopt(timerHandle);
        auto& ring = header();
        auto slotBytes = m_parameters.slotBytes();
        auto slotDuration = Seconds(static_cast<double>(m_parameters.slotFrames) / m_parameters.sampleRate);
        auto aheadLimitFrames = static_cast<uint64_t>(m_parameters.slotFrames) * m_parameters.gpuQueueSlots();
        auto aheadLimit = gst_util_uint64_scale(aheadLimitFrames, GST_SECOND, m_parameters.sampleRate);
        uint64_t pushedFrames = 0;
        bool deviceStarted = false;

        // After a flush (a seek, a loop) this process still holds gpuQueueSlots of old sound, and until the first new
        // slot arrives it queues silence. Left there, the new sound waits behind all of it: 60 ms of silence at every
        // loop. So step back and write over it, once at the flush and once more when the new sound starts. Not for
        // Web Audio and calls: they have too few slots ready to fill the queue up again at once.
        bool canStepBack = !m_parameters.isLowLatency();
        uint64_t lastFlushTo = ring.flushTo.load(std::memory_order_acquire);
        bool isWaitingForNewSound = false;
        bool isDiscontinuous = false;
        auto stepBack = [&] {
            auto frame = earliestFrame(pushedFrames);
            if (frame >= pushedFrames)
                return;
            pushedFrames = frame;
            isDiscontinuous = true;
        };

        while (!m_quit) {
            // The web process writes these; never trust them to be sane.
            uint64_t written = ring.written.load(std::memory_order_acquire);
            if (written < m_consumed)
                written = m_consumed;
            uint64_t flushTo = ring.flushTo.load(std::memory_order_acquire);
            if (flushTo > m_consumed && written > m_consumed) {
                m_consumed = std::min(flushTo, written);
                tookSlot();
            }
            if (written - m_consumed > m_parameters.slotCount) {
                m_consumed = written - m_parameters.slotCount;
                tookSlot();
            }

            if (canStepBack) {
                if (flushTo != lastFlushTo) {
                    lastFlushTo = flushTo;
                    isWaitingForNewSound = true;
                    stepBack();
                }
                if (isWaitingForNewSound && m_consumed < written) {
                    isWaitingForNewSound = false;
                    stepBack();
                }
            }

            // Feed no further than gpuQueueSlots ahead of what is heard. Left alone, appsrc and the device sink's own
            // ring buffer (WASAPI's holds 500 ms, whatever buffer-time asks) fill up; the web side counts all of it
            // as delay, more than its ring buffer covers, and the sink then drops what it writes: all of Web Audio,
            // and half a second after every seek or loop. Without a position (none reported), only appsrc's own
            // limit holds it back.
            if (pushedFrames >= aheadLimitFrames) {
                gint64 heard = 0;
                bool known = gst_element_query_position(m_pipeline.get(), GST_FORMAT_TIME, &heard) && heard >= 0;
                auto nextEnd = gst_util_uint64_scale(pushedFrames + m_parameters.slotFrames, GST_SECOND, m_parameters.sampleRate);
                if (known && nextEnd > static_cast<uint64_t>(heard) + aheadLimit) {
                    // GstAudioBaseSink starts its ring buffer (and so the position) only once that buffer is full,
                    // which this limit never lets happen: start it as soon as the pipeline plays.
                    if (!deviceStarted && !heard)
                        deviceStarted = startDeviceRingBuffer();
                    waitFor(timer.get(), slotDuration / 2);
                    continue;
                }
            }

            auto* buffer = gst_buffer_new_allocate(nullptr, slotBytes, nullptr);
            {
                GstMappedBuffer mapped(buffer, GST_MAP_WRITE);
                if (!mapped) {
                    gst_buffer_unref(buffer);
                    break;
                }
                if (m_consumed < written) {
                    // Copied out at once: the slot is free for the web process again as soon as tookSlot() says so.
                    memcpySpan(mapped.mutableSpan<uint8_t>(), slot(m_consumed));
                    ++m_consumed;
                    tookSlot();
                } else
                    zeroSpan(mapped.mutableSpan<uint8_t>());
            }

            GST_BUFFER_PTS(buffer) = gst_util_uint64_scale(pushedFrames, GST_SECOND, m_parameters.sampleRate);
            pushedFrames += m_parameters.slotFrames;
            auto end = gst_util_uint64_scale(pushedFrames, GST_SECOND, m_parameters.sampleRate);
            GST_BUFFER_DURATION(buffer) = end - GST_BUFFER_PTS(buffer);
            if (std::exchange(isDiscontinuous, false))
                GST_BUFFER_FLAG_SET(buffer, GST_BUFFER_FLAG_DISCONT);

            if (gst_app_src_push_buffer(GST_APP_SRC(m_appSource.get()), buffer) != GST_FLOW_OK)
                break;

            // What this process holds that hasn't been heard yet, for the web side's delay().
            gint64 position = 0;
            if (gst_element_query_position(m_pipeline.get(), GST_FORMAT_TIME, &position) && position >= 0)
                ring.queuedNanoseconds.store(static_cast<int64_t>(end) - position, std::memory_order_relaxed);
        }
    }

    RemoteAudioOutputParameters m_parameters;
    const Ref<SharedMemory> m_memory;
    IPC::Semaphore m_wakeUp;
    GRefPtr<GstElement> m_pipeline;
    GRefPtr<GstElement> m_appSource;
    RefPtr<Thread> m_thread;
    std::atomic<bool> m_quit { false };
    uint64_t m_consumed { 0 }; // only the feeder thread touches this after start()
};

WTF_MAKE_TZONE_ALLOCATED_IMPL(RemoteAudioOutputManager);

RemoteAudioOutputManager::RemoteAudioOutputManager(GPUConnectionToWebProcess& connection)
    : m_gpuConnectionToWebProcess(connection)
{
}

RemoteAudioOutputManager::~RemoteAudioOutputManager() = default;

void RemoteAudioOutputManager::ref() const
{
    m_gpuConnectionToWebProcess.get()->ref();
}

void RemoteAudioOutputManager::deref() const
{
    m_gpuConnectionToWebProcess.get()->deref();
}

void RemoteAudioOutputManager::close()
{
    m_streams.clear();
}

void RemoteAudioOutputManager::openStream(uint64_t streamID, String&& role, String&& deviceId, uint32_t sampleRate, uint32_t channels, uint32_t slotFrames, uint32_t slotCount, SharedMemory::Handle&& ring, IPC::Semaphore&& wakeUp, CompletionHandler<void(bool)>&& completionHandler)
{
    RefPtr connection = m_gpuConnectionToWebProcess.get();
    if (!connection) {
        completionHandler(false);
        return;
    }

    RemoteAudioOutputParameters parameters { WTF::move(role), WTF::move(deviceId), sampleRate, channels, slotFrames, slotCount };
    MESSAGE_CHECK_COMPLETION(decltype(m_streams)::isValidKey(streamID) && !m_streams.contains(streamID), completionHandler(false));
    MESSAGE_CHECK_COMPLETION(parameters.isValid(), completionHandler(false));

    auto memory = SharedMemory::map(WTF::move(ring), SharedMemory::Protection::ReadWrite);
    MESSAGE_CHECK_COMPLETION(memory && memory->size() >= parameters.memorySize(), completionHandler(false));

    auto output = RemoteAudioOutput::create(parameters, memory.releaseNonNull(), WTF::move(wakeUp));
    if (!output) {
        RELEASE_LOG_ERROR(Media, "RemoteAudioOutputManager: couldn't play a %u Hz, %u-channel stream", sampleRate, channels);
        completionHandler(false);
        return;
    }
    m_streams.add(streamID, WTF::move(output));
    completionHandler(true);
}

void RemoteAudioOutputManager::setStreamDevice(uint64_t streamID, String&& deviceId)
{
    // A stream that just closed or failed to open isn't an error: the web process may not know yet.
    if (!decltype(m_streams)::isValidKey(streamID))
        return;
    auto it = m_streams.find(streamID);
    if (it == m_streams.end())
        return;
    auto output = RemoteAudioOutput::moveToDevice(WTF::move(it->value), WTF::move(deviceId));
    if (output)
        m_streams.set(streamID, WTF::move(output));
    else {
        RELEASE_LOG_ERROR(Media, "RemoteAudioOutputManager: couldn't play a stream on any output device");
        m_streams.remove(streamID);
    }
}

void RemoteAudioOutputManager::closeStream(uint64_t streamID)
{
    if (decltype(m_streams)::isValidKey(streamID))
        m_streams.remove(streamID);
}

} // namespace WebKit

#undef MESSAGE_CHECK
#undef MESSAGE_CHECK_COMPLETION

#endif // ENABLE(GPU_PROCESS) && PLATFORM(WIN) && USE(GSTREAMER)
