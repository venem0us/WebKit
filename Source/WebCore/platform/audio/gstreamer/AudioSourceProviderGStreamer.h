/*
 *  Copyright (C) 2014 Igalia S.L
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

#pragma once

#if ENABLE(WEB_AUDIO) && ENABLE(VIDEO) && USE(GSTREAMER)

#include "AudioSourceProvider.h"
#include "AudioSourceProviderClient.h"
#include "GRefPtrGStreamer.h"
#include "MainThreadNotifier.h"
#include "WebAudioSourceProvider.h"
#include <atomic>
#include <gst/gst.h>
#include <limits>
#include <wtf/Forward.h>
#include <wtf/Lock.h>
#include <wtf/Noncopyable.h>

#if ENABLE(MEDIA_STREAM)
#include "GStreamerAudioStreamDescription.h"
#include "MediaStreamTrackPrivate.h"
#endif

typedef struct _GstAdapter GstAdapter;
typedef struct _GstAppSink GstAppSink;

namespace WebCore {

class AudioSourceProviderGStreamer final : public WebAudioSourceProvider {
public:
    static Ref<AudioSourceProviderGStreamer> create()
    {
        return adoptRef(*new AudioSourceProviderGStreamer());
    }

#if ENABLE(MEDIA_STREAM)
    static Ref<AudioSourceProviderGStreamer> create(MediaStreamTrackPrivate& source)
    {
        return adoptRef(*new AudioSourceProviderGStreamer(source));
    }
    AudioSourceProviderGStreamer(MediaStreamTrackPrivate&);
#endif

    void configureAudioBin(GstElement* audioBin, GstElement* audioSink);
    // The bin given to configureAudioBin(), and the platform sink inside it that plays to the speakers.
    GstElement* audioSinkBin() const { return m_audioSinkBin.get(); }
    GstElement* platformAudioSink() const { return m_platformAudioSink.get(); }

    void provideInput(AudioBus&, size_t framesToProcess) override;
    void setClient(WeakPtr<AudioSourceProviderClient>&&) override;
    const AudioSourceProviderClient* client() const { return m_client.get(); }

    void handleNewDeinterleavePad(GstPad*);
    void handleRemovedDeinterleavePad(GstPad*);

    GstFlowReturn handleSample(GstAppSink*);
    void clearAdapters();

private:
    AudioSourceProviderGStreamer();
    ~AudioSourceProviderGStreamer();

    void initialize();
    void copyGStreamerBuffersToAudioChannel(GstAdapter*, AudioBus&, int, size_t);
    void provideLiveCaptureInput(AudioBus&, size_t framesToProcess) WTF_REQUIRES_LOCK(m_adapterLock);
    size_t liveCaptureFramesToSkip(size_t availableFrames, size_t framesToProcess, size_t sampleRate) WTF_REQUIRES_LOCK(m_adapterLock);

    void determineSampleRate(const GstCaps*);

#if ENABLE(MEDIA_STREAM)
    WeakPtr<MediaStreamTrackPrivate> m_captureSource;
    const RefPtr<MediaStreamPrivate> m_streamPrivate;
    GRefPtr<GstElement> m_pipeline;
#endif
    enum MainThreadNotification {
        DeinterleavePadsConfigured = 1 << 0,
    };
    const Ref<MainThreadNotifier<MainThreadNotification>> m_notifier;
    GRefPtr<GstElement> m_audioSinkBin;
    GRefPtr<GstElement> m_platformAudioSink;
    WeakPtr<AudioSourceProviderClient> m_client;
    int m_deinterleaveSourcePads { 0 };
    int m_deinterleaveConfiguredSourcePads { 0 };
    HashMap<int, GRefPtr<GstAdapter>> m_adapters WTF_GUARDED_BY_LOCK(m_adapterLock);
    unsigned long m_deinterleavePadAddedHandlerId { 0 };
    unsigned long m_deinterleavePadRemovedHandlerId { 0 };
    Lock m_adapterLock;
    ASCIICString m_providerId;

    bool m_isLiveCapture { false };
    std::atomic<int> m_sampleRate { 0 };
    bool m_isBuffering WTF_GUARDED_BY_LOCK(m_adapterLock) { true };
    bool m_hasStartedLiveCapture WTF_GUARDED_BY_LOCK(m_adapterLock) { false };
    // The fewest frames left after a render quantum, and the frames rendered, since the surplus was last checked.
    size_t m_fewestFramesLeft WTF_GUARDED_BY_LOCK(m_adapterLock) { std::numeric_limits<size_t>::max() };
    size_t m_framesSinceSurplusCheck WTF_GUARDED_BY_LOCK(m_adapterLock) { 0 };
};

}
#endif // ENABLE(WEB_AUDIO) && ENABLE(VIDEO) && USE(GSTREAMER)
