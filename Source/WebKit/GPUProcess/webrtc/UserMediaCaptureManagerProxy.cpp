/*
 * Copyright (C) 2017-2025 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "UserMediaCaptureManagerProxy.h"

// Glass: the GStreamer port on Windows also captures cameras and microphones in the GPU process. It sends their
// samples in messages, so the audio ring buffer, audio session, TCC and IOSurface parts below stay Cocoa-only.
#if (PLATFORM(COCOA) || (PLATFORM(WIN) && USE(GSTREAMER))) && ENABLE(MEDIA_STREAM)

#include "Connection.h"
#include "Logging.h"
#include "RemoteVideoFrameObjectHeap.h"
#include "RemoteVideoFrameProxyProperties.h"
#include "SharedPreferencesForWebProcess.h"
#include "UserMediaCaptureManagerMessages.h"
#include "UserMediaCaptureManagerProxyMessages.h"
#include <WebCore/MediaConstraints.h>
#include <WebCore/PlatformMediaSessionManager.h>
#include <WebCore/RealtimeMediaSourceCenter.h>
#include <wtf/Borrow.h>
#include <wtf/NativePromise.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/UniqueRef.h>
#include <wtf/WeakPtr.h>

#if PLATFORM(COCOA)
#include "RemoteCaptureSampleManagerMessages.h"
#include "SharedCARingBuffer.h"
#include <WebCore/AudioSession.h>
#include <WebCore/AudioUtilities.h>
#include <WebCore/CARingBuffer.h>
#include <WebCore/ImageRotationSessionVT.h>
#include <WebCore/VideoFrameCV.h>
#include <WebCore/WebAudioBufferList.h>
#include <wtf/cocoa/Entitlements.h>
#else
#include "RemoteCaptureSampleManagerMessages.h"
#include <WebCore/GStreamerAudioData.h>
#include <WebCore/GStreamerCaptureDeviceMonitors.h>
#include <WebCore/GStreamerCommon.h>
#include <WebCore/SharedMemory.h>
#include <WebCore/VideoFrameGStreamer.h>
#include <gst/video/video.h>
#endif

#define MESSAGE_CHECK(assertion) MESSAGE_CHECK_BASE(assertion, m_connectionProxy->connection())
#define MESSAGE_CHECK_COMPLETION(assertion, completion) MESSAGE_CHECK_COMPLETION_BASE(assertion, m_connectionProxy->connection(), completion)

namespace WebKit {
using namespace WebCore;

class UserMediaCaptureManagerProxySourceProxy final
    : public RefCounted<UserMediaCaptureManagerProxySourceProxy>
    , public RealtimeMediaSourceObserver
    , private RealtimeMediaSource::AudioSampleObserver
    , private RealtimeMediaSource::VideoFrameObserver
    , public CanMakeCheckedPtr<UserMediaCaptureManagerProxySourceProxy> {
    WTF_MAKE_TZONE_ALLOCATED_INLINE(UserMediaCaptureManagerProxySourceProxy);
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(UserMediaCaptureManagerProxySourceProxy);
public:
    static Ref<UserMediaCaptureManagerProxySourceProxy> create(RealtimeMediaSourceIdentifier id, Ref<IPC::Connection>&& connection, ProcessIdentity&& resourceOwner, Ref<RealtimeMediaSource>&& source, RefPtr<RemoteVideoFrameObjectHeap>&& videoFrameObjectHeap) { return adoptRef(*new UserMediaCaptureManagerProxySourceProxy(id, WTF::move(connection), WTF::move(resourceOwner), WTF::move(source), WTF::move(videoFrameObjectHeap))); }
    ~UserMediaCaptureManagerProxySourceProxy()
    {
        unobserveMedia();
        m_source->removeObserver(*this);
    }

    void unobserveMedia()
    {
        if (!m_isObservingMedia)
            return;
        m_isObservingMedia = false;

        switch (m_source->type()) {
        case RealtimeMediaSource::Type::Audio:
            m_source->removeAudioSampleObserver(*this);
            break;
        case RealtimeMediaSource::Type::Video:
            m_source->removeVideoFrameObserver(*this);
            break;
        }
    }

    void observeMedia()
    {
        if (m_isObservingMedia)
            return;
        m_isObservingMedia = true;

        switch (m_source->type()) {
        case RealtimeMediaSource::Type::Audio:
            m_source->addAudioSampleObserver(*this);
            break;
        case RealtimeMediaSource::Type::Video:
            if (m_widthConstraint || m_heightConstraint || m_frameRateConstraint)
                m_source->addVideoFrameObserver(*this, { m_widthConstraint, m_heightConstraint }, m_frameRateConstraint);
            else
                m_source->addVideoFrameObserver(*this);
            break;
        }
    }

    NODELETE bool isObservingMedia() const { return m_isObservingMedia; }

    void whenReady(UserMediaCaptureManagerProxy::CreateSourceCallback&& createCallback)
    {
        m_source->whenReady([weakThis = WeakPtr { *this }, createCallback = WTF::move(createCallback)] (auto&& sourceError) mutable {
            RefPtr protectedThis = weakThis.get();
            if (!protectedThis) {
                createCallback(CaptureSourceError { "Source is no longer needed"_s, MediaAccessDenialReason::InvalidAccess }, { }, { });
                return;
            }
            createCallback(sourceError, protectedThis->settings(), protectedThis->source().capabilities());
        });
    }

    NODELETE bool isUsingSource(const RealtimeMediaSource& source) const { return m_source.ptr() == &source; }
    NODELETE RealtimeMediaSource& source() LIFETIME_BOUND { return m_source; }

#if PLATFORM(COCOA)
    void audioUnitWillStart() final
    {
#if PLATFORM(IOS_FAMILY)
        m_providePresentingApplicationPIDFunction();
#endif
        // FIXME: We should ensure that WebProcess sets up the AudioSession properly before starting to capture microphone.
        Ref session = AudioSession::singleton();
        RELEASE_LOG_ERROR_IF(!session->isActive() || session->category() != AudioSession::CategoryType::PlayAndRecord, WebRTC, "Audio session should be active (%d) and category should be play and record (%d)", session->isActive(), session->category() != AudioSession::CategoryType::PlayAndRecord);

        session->setCategory(AudioSession::CategoryType::PlayAndRecord, AudioSession::Mode::VideoChat, RouteSharingPolicy::Default);
        session->tryToSetActive(true)->whenSettled(RunLoop::mainSingleton(), [](auto&&) { });
    }
#endif

    void start()
    {
        // A compromised WebContent process may send StartProducingData repeatedly. Once we are
        // observing, prepareAudioDescription() would race the capture thread's audioSamplesAvailable().
        if (m_isObservingMedia)
            return;

        m_shouldReset = true;
        m_isStopped = false;
        m_source->start();

#if PLATFORM(COCOA)
        if (m_source->type() == RealtimeMediaSource::Type::Audio) {
            if (auto* description = m_source->audioStreamDescription())
                prepareAudioDescription(*description);
        }
#endif

        observeMedia();
    }

    void stop()
    {
        m_isStopped = true;
        m_source->stop();

        unobserveMedia();
    }

    void end()
    {
        m_isStopped = true;
        m_isEnded = true;
        m_source->requestToEnd(*this);
    }

    void setShouldApplyRotation() { m_source->setShouldApplyRotation(); }
    void setIsInBackground(bool value) { m_source->setIsInBackground(value); }

    bool updateVideoConstraints(const WebCore::MediaConstraints& constraints)
    {
        m_videoConstraints = constraints;

        auto resultingConstraints = m_source->extractVideoPresetConstraints(constraints);

        bool didChange = false;
        if (resultingConstraints.width) {
            didChange |= m_widthConstraint != *resultingConstraints.width;
            m_widthConstraint = *resultingConstraints.width;
        } else if (resultingConstraints.height) {
            didChange |= !!m_widthConstraint;
            m_widthConstraint = 0;
        }
        if (resultingConstraints.height) {
            didChange |= m_heightConstraint != *resultingConstraints.height;
            m_heightConstraint = *resultingConstraints.height;
        } else if (resultingConstraints.width) {
            didChange |= !!m_heightConstraint;
            m_heightConstraint = 0;
        }

        if (resultingConstraints.frameRate) {
            didChange |= m_frameRateConstraint != *resultingConstraints.frameRate;
            m_frameRateConstraint = *resultingConstraints.frameRate;
        } else {
            didChange |= !!m_frameRateConstraint;
            m_frameRateConstraint = 0;
        }

        return didChange;
    }

    void queueAndProcessSerialAction(Function<Ref<GenericPromise>()>&& action)
    {
        RELEASE_ASSERT(isMainRunLoop());

        Ref pendingAction = WTF::move(m_pendingAction);
        m_pendingAction = pendingAction->isResolved() ? action() : pendingAction->whenSettled(RunLoop::mainSingleton(), WTF::move(action));
    }

    void applyConstraints(WebCore::MediaConstraints&& constraints, CompletionHandler<void(std::optional<RealtimeMediaSource::ApplyConstraintsError>&&)> callback)
    {
        queueAndProcessSerialAction([weakThis = WeakPtr { *this }, constraints = WTF::move(constraints), callback = WTF::move(callback)]() mutable {
            RefPtr protectedThis = weakThis.get();
            if (!protectedThis) {
                callback(RealtimeMediaSource::ApplyConstraintsError { { }, { } });
                return GenericPromise::createAndResolve();
            }

            Ref source = protectedThis->m_source;
            if (source->type() != RealtimeMediaSource::Type::Video) {
                source->applyConstraints(constraints, WTF::move(callback));
                return GenericPromise::createAndResolve();
            }

            bool isObservingMedia = protectedThis->isObservingMedia();
            protectedThis->unobserveMedia();

            source->applyConstraints(constraints, [weakThis = WTF::move(weakThis), constraints, isObservingMedia, callback = WTF::move(callback)](auto&& error) mutable {
                RefPtr protectedThis = weakThis.get();
                if (!protectedThis) {
                    callback(RealtimeMediaSource::ApplyConstraintsError { { }, { } });
                    return;
                }

                if (!error) {
                    protectedThis->updateVideoConstraints(constraints);
                    protectedThis->m_settings = { };
                }

                if (isObservingMedia)
                    protectedThis->observeMedia();

                callback(WTF::move(error));
            });

            return GenericPromise::createAndResolve();
        });
    }

    const WebCore::RealtimeMediaSourceSettings& settings()
    {
        Ref source = m_source;
        if (source->type() != RealtimeMediaSource::Type::Video)
            return source->settings();

        if (!m_settings) {
            m_settings = source->settings();
            if (m_widthConstraint || m_heightConstraint) {
                auto desiredSize = source->computeResizedVideoFrameSize({ m_widthConstraint, m_heightConstraint }, source->intrinsicSize());

                auto videoFrameRotation = source->videoFrameRotation();
                if (videoFrameRotation == VideoFrameRotation::Left || videoFrameRotation == VideoFrameRotation::Right)
                    desiredSize = desiredSize.transposedSize();

                m_settings->setWidth(desiredSize.width());
                m_settings->setHeight(desiredSize.height());
            }

            if (m_frameRateConstraint && m_frameRateConstraint < m_settings->frameRate())
                m_settings->setFrameRate(m_frameRateConstraint);
        }

        return *m_settings;
    }

    void copySettings(UserMediaCaptureManagerProxySourceProxy& proxy)
    {
        m_settings = proxy.m_settings;
        m_widthConstraint = proxy.m_widthConstraint;
        m_heightConstraint = proxy.m_heightConstraint;
        m_frameRateConstraint = proxy.m_frameRateConstraint;
        m_videoConstraints = proxy.m_videoConstraints;
    }

    Ref<RealtimeMediaSource::TakePhotoNativePromise> takePhoto(PhotoSettings&& photoSettings)
    {
        RealtimeMediaSource::TakePhotoNativePromise::Producer takePhotoProducer;
        Ref<RealtimeMediaSource::TakePhotoNativePromise> takePhotoPromise = takePhotoProducer;

        queueAndProcessSerialAction([weakThis = WeakPtr { *this }, photoSettings = WTF::move(photoSettings), takePhotoProducer = WTF::move(takePhotoProducer)]() mutable -> Ref<GenericPromise> {
            RefPtr protectedThis = weakThis.get();
            if (!protectedThis) {
                takePhotoProducer.reject("Track has ended"_s);
                return GenericPromise::createAndResolve();
            }

            return protectedThis->source().takePhoto(WTF::move(photoSettings))->whenSettled(RunLoop::mainSingleton(), [takePhotoProducer = WTF::move(takePhotoProducer)] (auto&& result) mutable {
                ASSERT(isMainRunLoop());

                takePhotoProducer.settle(WTF::move(result));
                return GenericPromise::createAndResolve();
            });
        });

        return takePhotoPromise;
    }

    Ref<RealtimeMediaSource::PhotoCapabilitiesNativePromise> getPhotoCapabilities()
    {
        return m_source->getPhotoCapabilities();
    }

    Ref<RealtimeMediaSource::PhotoSettingsNativePromise> getPhotoSettings()
    {
        return m_source->getPhotoSettings();
    }

#if PLATFORM(IOS_FAMILY)
    void setProvidePresentingApplicationPIDFunction(Function<void()>&& providePresentingApplicationPIDFunction)
    {
        m_providePresentingApplicationPIDFunction = WTF::move(providePresentingApplicationPIDFunction);
    }
#endif

private:
    UserMediaCaptureManagerProxySourceProxy(RealtimeMediaSourceIdentifier id, Ref<IPC::Connection>&& connection, ProcessIdentity&& resourceOwner, Ref<RealtimeMediaSource>&& source, RefPtr<RemoteVideoFrameObjectHeap>&& videoFrameObjectHeap)
        : m_id(id)
        , m_connection(WTF::move(connection))
        , m_resourceOwner(WTF::move(resourceOwner))
        , m_source(WTF::move(source))
        , m_videoFrameObjectHeap(WTF::move(videoFrameObjectHeap))
    {
        m_source->addObserver(*this);
#if PLATFORM(COCOA)
        m_source->setCanUseIOSurface();
#endif
    }

    // CheckedPtr interface
    uint32_t checkedPtrCount() const final { return CanMakeCheckedPtr::checkedPtrCount(); }
    uint32_t checkedPtrCountWithoutThreadCheck() const final { return CanMakeCheckedPtr::checkedPtrCountWithoutThreadCheck(); }
    void incrementCheckedPtrCount() const final { CanMakeCheckedPtr::incrementCheckedPtrCount(); }
    void decrementCheckedPtrCount() const final { CanMakeCheckedPtr::decrementCheckedPtrCount(); }
    void setDidBeginCheckedPtrDeletion() final { CanMakeCheckedPtr::setDidBeginCheckedPtrDeletion(); }

    void sourceStopped() final
    {
        m_connection->send(Messages::UserMediaCaptureManager::SourceStopped(m_id, m_source->captureDidFail()), 0);
    }

    void sourceMutedChanged() final
    {
        m_connection->send(Messages::UserMediaCaptureManager::SourceMutedChanged(m_id, m_source->muted(), m_source->interrupted()), 0);
    }

    void sourceSettingsChanged() final
    {
        m_settings = { };
        m_connection->send(Messages::UserMediaCaptureManager::SourceSettingsChanged(m_id, settings()), 0);
    }

    void sourceConfigurationChanged() final
    {
        Ref source = m_source;
        auto deviceType = source->deviceType();

        if (m_isObservingMedia && CaptureDevice::isVideoScreenShare(deviceType) && m_videoConstraints && updateVideoConstraints(*m_videoConstraints)) {
            source->removeVideoFrameObserver(*this);
            source->addVideoFrameObserver(*this, { m_widthConstraint, m_heightConstraint }, m_frameRateConstraint);
        }

        m_settings = { };
        m_connection->send(Messages::UserMediaCaptureManager::SourceConfigurationChanged(m_id, source->persistentID(), settings(), source->capabilities()), 0);
    }

#if PLATFORM(COCOA)
    void prepareAudioDescription(const AudioStreamDescription& description)
    {
        m_captureSemaphore = makeUnique<IPC::Semaphore>();
        ASSERT(description.platformDescription().type == PlatformDescription::CAAudioStreamBasicType);
        m_description = *std::get<const AudioStreamBasicDescription*>(description.platformDescription().description);

        // Allocate a ring buffer large enough to contain 2 seconds of audio.
        auto result = ProducerSharedCARingBuffer::allocate(*m_description, m_description->sampleRate() * 2);
        RELEASE_ASSERT(result); // FIXME(https://bugs.webkit.org/show_bug.cgi?id=262690): Handle allocation failure.
        auto [ringBuffer, audioHandle] = WTF::move(*result);
        m_ringBuffer = WTF::move(ringBuffer);
        m_audioHandle = WTF::move(audioHandle);
    }

    // May get called on a background thread.
    void audioSamplesAvailable(const MediaTime& time, const PlatformAudioData& audioData, const AudioStreamDescription& description, size_t numberOfFrames) final
    {
        bool descriptionChanged = m_description != description;
        if (descriptionChanged || m_shouldReset) {
            m_shouldReset = false;
            m_writeOffset = 0;
            m_remainingFrameCount = 0;
            m_startTime = time;
            m_frameChunkSize = std::max(WebCore::AudioUtilities::renderQuantumSize, AudioSession::singleton().preferredBufferSize());

            ASSERT(descriptionChanged || m_audioHandle);

            DisableMallocRestrictionsForCurrentThreadScope scope;
            if (descriptionChanged)
                prepareAudioDescription(description);

            m_connection->send(Messages::RemoteCaptureSampleManager::AudioStorageChanged(m_id, WTF::move(*m_audioHandle), *m_description, *m_captureSemaphore, m_startTime, m_frameChunkSize), 0);
            m_audioHandle = { };
        }

        m_ringBuffer->store(downcast<WebAudioBufferList>(audioData).list(), numberOfFrames, m_writeOffset);
        m_writeOffset += numberOfFrames;

        size_t framesToSend = numberOfFrames + m_remainingFrameCount;
        size_t signalCount = framesToSend / m_frameChunkSize;
        m_remainingFrameCount = framesToSend - (signalCount * m_frameChunkSize);
        for (unsigned i = 0; i < signalCount; ++i)
            m_captureSemaphore->signal();
    }
#else
    // Glass: called on the microphone's GStreamer thread, about 100 times a second with 10 ms of sound (a few KB).
    // Each buffer goes to the web process in a message of its own, format included: nothing is shared with the web
    // process, and nothing has to be rebuilt when the format changes or either process restarts.
    void audioSamplesAvailable(const MediaTime& presentationTime, const PlatformAudioData& audioData, const AudioStreamDescription&, size_t) final
    {
        auto* gstreamerData = dynamicDowncast<GStreamerAudioData>(audioData);
        if (!gstreamerData)
            return;

        const auto& sample = gstreamerData->getSample();
        auto* caps = sample ? gst_sample_get_caps(sample.get()) : nullptr;
        auto* buffer = sample ? gst_sample_get_buffer(sample.get()) : nullptr;
        if (!caps || !buffer)
            return;

        DisableMallocRestrictionsForCurrentThreadScope scope;

        bool formatChanged = m_audioCaps.get() != caps && (!m_audioCaps || !gst_caps_is_equal(m_audioCaps.get(), caps));
        if (formatChanged) {
            GUniquePtr<char> capsString(gst_caps_to_string(caps));
            m_audioCaps = caps;
            m_audioCapsString = String::fromLatin1(capsString.get());
        }

        // The web process answers its pipelines' latency queries with this. It is known once the capture runs.
        if (m_shouldReset.exchange(false) || formatChanged || !GST_CLOCK_TIME_IS_VALID(m_audioLatency.first))
            m_audioLatency = m_source->queryCaptureLatency();

        GstMappedBuffer mappedBuffer(buffer, GST_MAP_READ);
        if (!mappedBuffer)
            return;
        m_connection->send(Messages::RemoteCaptureSampleManager::AudioSamplesAvailableGStreamer(m_id, mappedBuffer.span<uint8_t>(), m_audioCapsString, presentationTime, m_audioLatency.first, m_audioLatency.second), 0);
    }
#endif

    void videoFrameAvailable(VideoFrame& frame, VideoFrameTimeMetadata metadata) final
    {
        if (m_resourceOwner)
            frame.setOwnershipIdentity(m_resourceOwner);

#if PLATFORM(COCOA)
        if (!m_videoFrameObjectHeap) {
            m_connection->send(Messages::RemoteCaptureSampleManager::VideoFrameAvailableCV(m_id, frame.pixelBuffer(), frame.rotation(), frame.isMirrored(), frame.presentationTime(), metadata), 0);
            return;
        }

        auto properties = remoteVideoFrameProxyProperties(frame);
        auto reference = m_videoFrameObjectHeap->add(frame);
        m_connection->send(Messages::RemoteCaptureSampleManager::VideoFrameAvailable(m_id, reference, properties, metadata), 0);
#else
        sendGStreamerVideoFrame(frame, metadata);
#endif
    }

#if !PLATFORM(COCOA)
    // Glass: the GStreamer port has no cross-process video frame object, so each frame's bytes are copied into
    // read-only shared memory that the web process wraps without copying again. A frame that can't be sent is dropped.
    void sendGStreamerVideoFrame(VideoFrame& frame, VideoFrameTimeMetadata metadata)
    {
        RefPtr gstreamerFrame = dynamicDowncast<VideoFrameGStreamer>(frame);
        if (!gstreamerFrame)
            return;

        auto sample = gstreamerFrame->memoryType() == VideoFrameGStreamer::MemoryType::System ? gstreamerFrame->sample() : gstreamerFrame->downloadSample();
        auto* caps = sample ? gst_sample_get_caps(sample.get()) : nullptr;
        auto* buffer = sample ? gst_sample_get_buffer(sample.get()) : nullptr;
        GstVideoInfo info;
        if (!caps || !buffer || !gst_video_info_from_caps(&info, caps))
            return;

        std::array<uint64_t, 4> planeOffsets { };
        std::array<int32_t, 4> planeStrides { };
        auto* videoMeta = gst_buffer_get_video_meta(buffer);
        for (unsigned plane = 0; plane < GST_VIDEO_INFO_N_PLANES(&info) && plane < planeOffsets.size(); ++plane) {
            planeOffsets[plane] = videoMeta ? videoMeta->offset[plane] : GST_VIDEO_INFO_PLANE_OFFSET(&info, plane);
            planeStrides[plane] = videoMeta ? videoMeta->stride[plane] : GST_VIDEO_INFO_PLANE_STRIDE(&info, plane);
        }

        GstMappedBuffer mappedBuffer(buffer, GST_MAP_READ);
        if (!mappedBuffer)
            return;
        auto frameData = SharedMemory::Handle::createCopy(mappedBuffer.span<uint8_t>(), SharedMemory::Protection::ReadOnly);
        if (!frameData)
            return;

        GUniquePtr<char> capsString(gst_caps_to_string(caps));
        m_connection->send(Messages::RemoteCaptureSampleManager::VideoFrameAvailableGStreamer(m_id, WTF::move(*frameData), String::fromLatin1(capsString.get()), planeOffsets, planeStrides, frame.rotation(), frame.isMirrored(), frame.presentationTime(), metadata), 0);
    }
#endif

    bool preventSourceFromEnding()
    {
        // Do not allow the source to end if we are still using it.
        return !m_isEnded;
    }

    bool m_isObservingMedia { false };
    bool m_isStopped { false };
    bool m_isEnded { false };
    std::atomic<bool> m_shouldReset { false };

    RealtimeMediaSourceIdentifier m_id;
    const Ref<IPC::Connection> m_connection;
    ProcessIdentity m_resourceOwner;
    const Ref<RealtimeMediaSource> m_source;
#if PLATFORM(COCOA)
    std::unique_ptr<ProducerSharedCARingBuffer> m_ringBuffer;
    std::optional<CAAudioStreamDescription> m_description;
    const std::unique_ptr<ImageRotationSessionVT> m_rotationSession;
    std::unique_ptr<IPC::Semaphore> m_captureSemaphore;
    std::optional<ConsumerSharedCARingBufferHandle> m_audioHandle;
    int64_t m_writeOffset { 0 };
    int64_t m_remainingFrameCount { 0 };
    size_t m_frameChunkSize { 0 };
    MediaTime m_startTime;
#else
    // Used on the microphone's GStreamer thread only.
    GRefPtr<GstCaps> m_audioCaps;
    String m_audioCapsString;
    std::pair<GstClockTime, GstClockTime> m_audioLatency { GST_CLOCK_TIME_NONE, GST_CLOCK_TIME_NONE };
#endif
    const RefPtr<RemoteVideoFrameObjectHeap> m_videoFrameObjectHeap;
#if PLATFORM(IOS_FAMILY)
    Function<void()> m_providePresentingApplicationPIDFunction;
#endif

    std::optional<WebCore::RealtimeMediaSourceSettings> m_settings;
    int m_widthConstraint { 0 };
    int m_heightConstraint { 0 };
    double m_frameRateConstraint { 0 };

    std::optional<MediaConstraints> m_videoConstraints;
    Ref<GenericPromise> m_pendingAction { GenericPromise::createAndResolve() };
};

WTF_MAKE_TZONE_ALLOCATED_IMPL(UserMediaCaptureManagerProxy);

Ref<UserMediaCaptureManagerProxy> UserMediaCaptureManagerProxy::create(UniqueRef<ConnectionProxy>&& connectionProxy)
{
    return adoptRef(*new UserMediaCaptureManagerProxy(WTF::move(connectionProxy)));
}

UserMediaCaptureManagerProxy::UserMediaCaptureManagerProxy(UniqueRef<ConnectionProxy>&& connectionProxy)
    : m_connectionProxy(WTF::move(connectionProxy))
{
    m_connectionProxy->addMessageReceiver(Messages::UserMediaCaptureManagerProxy::messageReceiverName(), *this);
}

UserMediaCaptureManagerProxy::~UserMediaCaptureManagerProxy()
{
    m_connectionProxy->removeMessageReceiver(Messages::UserMediaCaptureManagerProxy::messageReceiverName());
}

CaptureSourceOrError UserMediaCaptureManagerProxy::createMicrophoneSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* mediaConstraints, PageIdentifier pageIdentifier)
{
    auto sourceOrError = RealtimeMediaSourceCenter::singleton().audioCaptureFactory().createAudioCaptureSource(device, WTF::move(hashSalts), mediaConstraints, pageIdentifier);
    if (!sourceOrError)
        return sourceOrError;

    Ref source = sourceOrError.source();

#if PLATFORM(IOS_FAMILY)
    auto& perPageSources = m_pageSources.ensure(pageIdentifier, [] {
        return PageSources { };
    }).iterator->value;

    // FIXME: Support multiple microphones simultaneously.
    if (RefPtr microphoneSource = perPageSources.microphoneSource.get()) {
        if (microphoneSource->persistentID() != device.persistentId() && !microphoneSource->isEnded()) {
            RELEASE_LOG_ERROR(WebRTC, "Ending microphone source as new source is using a different device.");
            // FIXME: We should probably fail the capture in a way that shows a specific console log message.
            microphoneSource->endImmediatly();
        }
    }

    perPageSources.microphoneSource = ThreadSafeWeakPtr { source.get() };
#endif

    return source;
}

NODELETE static bool canCaptureFromMultipleCameras()
{
#if PLATFORM(IOS_FAMILY)
    return false;
#else
    return true;
#endif
}

CaptureSourceOrError UserMediaCaptureManagerProxy::createCameraSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, PageIdentifier pageIdentifier)
{
    auto& perPageSources = m_pageSources.ensure(pageIdentifier, [] {
        return PageSources { };
    }).iterator->value;
    for (Ref cameraSource : perPageSources.cameraSources) {
        // FIXME: Optimize multiple concurrent cameras.
        if (cameraSource->persistentID() == device.persistentId() && !cameraSource->isEnded()) {
            // We can reuse the source, let's do it.
            auto source = cameraSource->clone();
            perPageSources.cameraSources.add(source.get());
            return source;
        }
    }

    auto sourceOrError = RealtimeMediaSourceCenter::singleton().videoCaptureFactory().createVideoCaptureSource(device, WTF::move(hashSalts), nullptr, pageIdentifier);
    if (!sourceOrError)
        return sourceOrError;

    if (!canCaptureFromMultipleCameras()) {
        perPageSources.cameraSources.forEach([](auto& source) {
            RELEASE_LOG_ERROR(WebRTC, "Ending camera source as new source is using a different device.");
            // FIXME: We should probably fail the capture in a way that shows a specific console log message.
            source.endImmediatly();
        });
    }

    auto source = sourceOrError.source();
    source->monitorOrientation(m_orientationNotifier);
    m_connectionProxy->startMonitoringCaptureDeviceRotation(pageIdentifier, device.persistentId());
    perPageSources.cameraSources.add(source.get());
    return source;
}

#if PLATFORM(COCOA)
void UserMediaCaptureManagerProxy::createMediaSourceForCaptureDeviceWithConstraints(RealtimeMediaSourceIdentifier id, const CaptureDevice& device, WebCore::MediaDeviceHashSalts&& hashSalts, MediaConstraints&& mediaConstraints, bool shouldUseGPUProcessRemoteFrames, PageIdentifier pageIdentifier, CreateSourceCallback&& completionHandler)
{
    createMediaSource(id, device, WTF::move(hashSalts), WTF::move(mediaConstraints), shouldUseGPUProcessRemoteFrames, pageIdentifier, WTF::move(completionHandler));
}
#else
// Glass: creating a source looks its device up, which starts the GStreamer device monitor if it isn't running (a new GPU
// process that takes over captures, or a device change just stopped it). That can take seconds, and the UI process ends
// a GPU process whose main thread doesn't answer for 3 s, so start it on another thread first. What the web process asks
// of the source meanwhile waits in m_pendingSources and runs, in order, once the source exists.
void UserMediaCaptureManagerProxy::createMediaSourceForCaptureDeviceWithConstraints(RealtimeMediaSourceIdentifier id, const CaptureDevice& device, WebCore::MediaDeviceHashSalts&& hashSalts, MediaConstraints&& mediaConstraints, bool shouldUseGPUProcessRemoteFrames, PageIdentifier pageIdentifier, CreateSourceCallback&& completionHandler)
{
    // Only cameras and microphones are opened here on Windows: refuse anything else a web process asks for.
    bool isMicrophone = device.type() == WebCore::CaptureDevice::DeviceType::Microphone;
    bool isCamera = device.type() == WebCore::CaptureDevice::DeviceType::Camera;
    if ((!isMicrophone && !isCamera) || !m_connectionProxy->willStartCapture(device.type(), pageIdentifier)) {
        completionHandler({ "Request is not allowed"_s, WebCore::MediaAccessDenialReason::PermissionDenied }, { }, { });
        return;
    }

    if (m_proxies.contains(id) || !m_pendingSources.add(id, Vector<Function<void()>> { }).isNewEntry) {
        completionHandler({ "Source already exists"_s, WebCore::MediaAccessDenialReason::InvalidAccess }, { }, { });
        return;
    }

    WebCore::startGStreamerCaptureDeviceMonitors(isMicrophone, isCamera, [weakThis = WeakPtr { *this }, id, device = CaptureDevice { device }, hashSalts = WTF::move(hashSalts), mediaConstraints = WTF::move(mediaConstraints), shouldUseGPUProcessRemoteFrames, pageIdentifier, completionHandler = WTF::move(completionHandler)]() mutable {
        RefPtr protectedThis = weakThis.get();
        // close() and clear() forget the sources still to be created.
        if (!protectedThis || !protectedThis->m_pendingSources.contains(id)) {
            completionHandler({ "Source is no longer needed"_s, WebCore::MediaAccessDenialReason::InvalidAccess }, { }, { });
            return;
        }
        protectedThis->createMediaSource(id, device, WTF::move(hashSalts), WTF::move(mediaConstraints), shouldUseGPUProcessRemoteFrames, pageIdentifier, WTF::move(completionHandler));
        protectedThis->runPendingActions(id);
    });
}

bool UserMediaCaptureManagerProxy::waitForPendingSource(RealtimeMediaSourceIdentifier id, Function<void()>&& action)
{
    auto iterator = m_pendingSources.find(id);
    if (iterator == m_pendingSources.end())
        return false;
    iterator->value.append(WTF::move(action));
    return true;
}

void UserMediaCaptureManagerProxy::runPendingActions(RealtimeMediaSourceIdentifier id)
{
    // Taken out first: the actions call the message handlers again, which must no longer wait.
    auto actions = m_pendingSources.take(id);
    for (auto& action : actions)
        action();
}
#endif

void UserMediaCaptureManagerProxy::createMediaSource(RealtimeMediaSourceIdentifier id, const CaptureDevice& device, WebCore::MediaDeviceHashSalts&& hashSalts, MediaConstraints&& mediaConstraints, bool shouldUseGPUProcessRemoteFrames, PageIdentifier pageIdentifier, CreateSourceCallback&& completionHandler)
{
    if (!m_connectionProxy->willStartCapture(device.type(), pageIdentifier)) {
        completionHandler({ "Request is not allowed"_s, WebCore::MediaAccessDenialReason::PermissionDenied }, { }, { });
        return;
    }

    auto* constraints = mediaConstraints.isValid ? &mediaConstraints : nullptr;

    CaptureSourceOrError sourceOrError;
    switch (device.type()) {
    case WebCore::CaptureDevice::DeviceType::Microphone:
        sourceOrError = createMicrophoneSource(device, WTF::move(hashSalts), constraints, pageIdentifier);
        break;
    case WebCore::CaptureDevice::DeviceType::Camera:
    case WebCore::CaptureDevice::DeviceType::Canvas:
        sourceOrError = createCameraSource(device, WTF::move(hashSalts), pageIdentifier);
        break;
    case WebCore::CaptureDevice::DeviceType::Screen:
    case WebCore::CaptureDevice::DeviceType::Window:
    case WebCore::CaptureDevice::DeviceType::BrowserTab:
        sourceOrError = RealtimeMediaSourceCenter::singleton().displayCaptureFactory().createDisplayCaptureSource(device, WTF::move(hashSalts), nullptr, pageIdentifier);
        break;
    case WebCore::CaptureDevice::DeviceType::SystemAudio:
    case WebCore::CaptureDevice::DeviceType::Speaker:
    case WebCore::CaptureDevice::DeviceType::Unknown:
        ASSERT_NOT_REACHED();
        break;
    }

    if (!sourceOrError) {
        completionHandler(WTF::move(sourceOrError.error), { }, { });
        return;
    }

    auto source = sourceOrError.source();
#if !RELEASE_LOG_DISABLED
    source->setLogger(protect(m_connectionProxy->logger()), LoggerHelper::uniqueLogIdentifier());
#endif

    ASSERT(!m_proxies.contains(id));
    Ref connection = m_connectionProxy->connection();
    RefPtr remoteVideoFrameObjectHeap = shouldUseGPUProcessRemoteFrames ? m_connectionProxy->remoteVideoFrameObjectHeap() : nullptr;
    auto proxy = UserMediaCaptureManagerProxySourceProxy::create(id, WTF::move(connection), m_connectionProxy->resourceOwner(), WTF::move(source), WTF::move(remoteVideoFrameObjectHeap));

#if PLATFORM(IOS_FAMILY)
    proxy->setProvidePresentingApplicationPIDFunction([weakThis = WeakPtr { *this }, pageIdentifier] {
        if (RefPtr protectedThis = weakThis.get())
            protectedThis->m_connectionProxy->providePresentingApplicationPID(pageIdentifier);
    });
#endif

    auto completeSetup = [](UserMediaCaptureManagerProxySourceProxy& proxy, CreateSourceCallback&& completionHandler) mutable {
        proxy.whenReady(WTF::move(completionHandler));
    };

    if (!constraints || proxy->source().type() != RealtimeMediaSource::Type::Video) {
        completeSetup(proxy, WTF::move(completionHandler));
        m_proxies.add(id, WTF::move(proxy));
        return;
    }

    MESSAGE_CHECK_COMPLETION(constraints->mandatoryConstraints.isValid(), completionHandler({ "Invalid mandatoryConstraints"_s, WebCore::MediaAccessDenialReason::InvalidConstraint }, { }, { }));
    for (const auto& advancedConstraint : borrow(constraints->advancedConstraints))
        MESSAGE_CHECK_COMPLETION(advancedConstraint.isValid(), completionHandler({ "Invalid advancedConstraints"_s, WebCore::MediaAccessDenialReason::InvalidConstraint }, { }, { }));

    proxy->applyConstraints(WTF::move(mediaConstraints), [weakProxy = WeakPtr { proxy }, completionHandler = WTF::move(completionHandler), completeSetup = WTF::move(completeSetup)](auto&& error) mutable {
        RefPtr protectedProxy = weakProxy.get();
        if (error || !protectedProxy) {
            completionHandler(CaptureSourceError { error->invalidConstraint }, { }, { });
            return;
        }

        completeSetup(*protectedProxy, WTF::move(completionHandler));
    });

    m_proxies.add(id, WTF::move(proxy));
}

void UserMediaCaptureManagerProxy::startProducingData(RealtimeMediaSourceIdentifier id, WebCore::PageIdentifier pageIdentifier)
{
#if !PLATFORM(COCOA)
    if (waitForPendingSource(id, [this, id, pageIdentifier] { startProducingData(id, pageIdentifier); }))
        return;
#endif
    RefPtr proxy = m_proxies.get(id);
    if (!proxy)
        return;

    Ref source = proxy->source();
    if (auto failure = applyCaptureEnvironment(source->deviceType(), pageIdentifier)) {
        if (*failure == CaptureEnvironmentFailure::NoMediaEnvironment)
            source->captureFailed();
        return;
    }

    m_connectionProxy->startProducingData(source->deviceType(), pageIdentifier);
    proxy->start();
}

auto UserMediaCaptureManagerProxy::applyCaptureEnvironment(CaptureDevice::DeviceType deviceType, WebCore::PageIdentifier pageIdentifier) -> std::optional<CaptureEnvironmentFailure>
{
    if (!m_connectionProxy->setCaptureAttributionString()) {
        RELEASE_LOG_ERROR(WebRTC, "Unable to set capture attribution, failing capture.");
        return CaptureEnvironmentFailure::NoAttribution;
    }

#if ENABLE(APP_PRIVACY_REPORT)
    m_connectionProxy->setTCCIdentity();
#endif
#if ENABLE(EXTENSION_MEDIA_CAPABILITIES) && !PLATFORM(IOS_FAMILY_SIMULATOR)
    bool hasValidMediaEnvironmentOrIdentity = m_connectionProxy->setCurrentMediaEnvironment(pageIdentifier) || RealtimeMediaSourceCenter::singleton().hasIdentity();
    if (!hasValidMediaEnvironmentOrIdentity && deviceType == CaptureDevice::DeviceType::Camera
        && WTF::processHasEntitlement("com.apple.developer.web-browser-engine.rendering"_s)) {
        RELEASE_LOG_ERROR(WebRTC, "Unable to set media environment, failing capture.");
        return CaptureEnvironmentFailure::NoMediaEnvironment;
    }
#else
    UNUSED_PARAM(deviceType);
    UNUSED_PARAM(pageIdentifier);
#endif // ENABLE(EXTENSION_MEDIA_CAPABILITIES) && !PLATFORM(IOS_FAMILY_SIMULATOR)
    return std::nullopt;
}

void UserMediaCaptureManagerProxy::reapplyCaptureEnvironment(WebCore::PageIdentifier pageIdentifier)
{
    for (Ref proxy : m_proxies.values()) {
        Ref source = proxy->source();
        auto sourcePageIdentifier = source->pageIdentifier();
        if (!sourcePageIdentifier || *sourcePageIdentifier != pageIdentifier || !source->isProducingData())
            continue;

        if (applyCaptureEnvironment(source->deviceType(), pageIdentifier))
            RELEASE_LOG_ERROR(WebRTC, "UserMediaCaptureManagerProxy::reapplyCaptureEnvironment failed for a running capture");
#if PLATFORM(IOS_FAMILY)
        m_connectionProxy->providePresentingApplicationPID(pageIdentifier);
#endif
        return;
    }
}

void UserMediaCaptureManagerProxy::stopProducingData(RealtimeMediaSourceIdentifier id)
{
#if !PLATFORM(COCOA)
    if (waitForPendingSource(id, [this, id] { stopProducingData(id); }))
        return;
#endif
    if (RefPtr proxy = m_proxies.get(id))
        proxy->stop();
}

void UserMediaCaptureManagerProxy::removeSource(RealtimeMediaSourceIdentifier id)
{
#if !PLATFORM(COCOA)
    if (waitForPendingSource(id, [this, id] { removeSource(id); }))
        return;
#endif
    RefPtr removedProxy = m_proxies.take(id);
    if (!removedProxy)
        return;

    Ref source = removedProxy->source();

    for (auto& proxy : m_proxies.values()) {
        if (proxy->isUsingSource(source))
            return;
    }

    if (auto pageIdentifier = source->pageIdentifier()) {
        Borrow pageSourcesMap { m_pageSources };
        auto iterator = pageSourcesMap->find(*pageIdentifier);
        if (iterator != pageSourcesMap->end()) {
            auto& pageSources = iterator->value;
            if (source->deviceType() == WebCore::CaptureDevice::DeviceType::Camera) {
                if (pageSources.cameraSources.remove(source.get())) {
                    bool shouldContinueMonitoring = false;
                    pageSources.cameraSources.forEach([&] (auto& cameraSource) {
                        shouldContinueMonitoring |= cameraSource.persistentID() == source->persistentID() && !cameraSource.isEnded();
                    });
                    if (!shouldContinueMonitoring)
                        m_connectionProxy->stopMonitoringCaptureDeviceRotation(*pageIdentifier, source->persistentID());
                }
#if PLATFORM(IOS_FAMILY)
            } else if (source->deviceType() == WebCore::CaptureDevice::DeviceType::Microphone) {
                if (source.ptr() == pageSources.microphoneSource.get().get())
                    iterator->value.microphoneSource = nullptr;
#endif
            }
        }
    }
}

void UserMediaCaptureManagerProxy::capabilities(RealtimeMediaSourceIdentifier id, CompletionHandler<void(RealtimeMediaSourceCapabilities&&)>&& completionHandler)
{
    RealtimeMediaSourceCapabilities capabilities;
    if (RefPtr proxy = m_proxies.get(id))
        capabilities = proxy->source().capabilities();
    completionHandler(WTF::move(capabilities));
}

void UserMediaCaptureManagerProxy::applyConstraints(RealtimeMediaSourceIdentifier id, WebCore::MediaConstraints&& constraints)
{
#if !PLATFORM(COCOA)
    if (m_pendingSources.contains(id)) {
        waitForPendingSource(id, [this, id, constraints = WTF::move(constraints)]() mutable { applyConstraints(id, WTF::move(constraints)); });
        return;
    }
#endif
    RefPtr proxy = m_proxies.get(id);
    if (!proxy) {
        protect(m_connectionProxy->connection())->send(Messages::UserMediaCaptureManager::ApplyConstraintsFailed(id, { }, "Unknown source"_s), 0);
        return;
    }

    MESSAGE_CHECK(constraints.mandatoryConstraints.isValid());
    for (const auto& advancedConstraint : borrow(constraints.advancedConstraints))
        MESSAGE_CHECK(advancedConstraint.isValid());

    proxy->applyConstraints(WTF::move(constraints), [id, proxy, connection = protect(m_connectionProxy->connection())](auto&& result) {
        if (result) {
            connection->send(Messages::UserMediaCaptureManager::ApplyConstraintsFailed(id, result->invalidConstraint, result->message), 0);
            return;
        }

        connection->send(Messages::UserMediaCaptureManager::ApplyConstraintsSucceeded(id, proxy->settings()), 0);
    });
}

void UserMediaCaptureManagerProxy::clone(RealtimeMediaSourceIdentifier clonedID, RealtimeMediaSourceIdentifier newSourceID, WebCore::PageIdentifier pageIdentifier)
{
#if !PLATFORM(COCOA)
    MESSAGE_CHECK(!m_pendingSources.contains(newSourceID));
    if (m_pendingSources.contains(clonedID)) {
        // What the web process asks of the clone has to wait too.
        m_pendingSources.add(newSourceID, Vector<Function<void()>> { });
        waitForPendingSource(clonedID, [this, clonedID, newSourceID, pageIdentifier] {
            auto actions = m_pendingSources.take(newSourceID);
            // Creating the original may have failed (the web process has been told, and ends it and its clones).
            if (!m_proxies.contains(clonedID))
                return;
            clone(clonedID, newSourceID, pageIdentifier);
            for (auto& action : actions)
                action();
        });
        return;
    }
#endif
    MESSAGE_CHECK(m_proxies.contains(clonedID));
    MESSAGE_CHECK(!m_proxies.contains(newSourceID));
    if (RefPtr proxy = m_proxies.get(clonedID)) {
        auto sourceClone = proxy->source().clone();
        if (sourceClone->deviceType() == WebCore::CaptureDevice::DeviceType::Camera) {
            m_pageSources.ensure(pageIdentifier, [] {
                return PageSources { };
            }).iterator->value.cameraSources.add(sourceClone.get());
        }

        Ref connection = m_connectionProxy->connection();
        RefPtr remoteVideoFrameObjectHeap = m_connectionProxy->remoteVideoFrameObjectHeap();
        auto cloneProxy = UserMediaCaptureManagerProxySourceProxy::create(newSourceID, WTF::move(connection), m_connectionProxy->resourceOwner(), WTF::move(sourceClone), WTF::move(remoteVideoFrameObjectHeap));
        cloneProxy->copySettings(*proxy);
#if PLATFORM(IOS_FAMILY)
        cloneProxy->setProvidePresentingApplicationPIDFunction([weakThis = WeakPtr { *this }, pageIdentifier] {
            if (RefPtr protectedThis = weakThis.get())
                protectedThis->m_connectionProxy->providePresentingApplicationPID(pageIdentifier);
        });
#endif
        if (proxy->isObservingMedia())
            cloneProxy->observeMedia();
        m_proxies.add(newSourceID, WTF::move(cloneProxy));
    }
}

void UserMediaCaptureManagerProxy::takePhoto(RealtimeMediaSourceIdentifier sourceID, WebCore::PhotoSettings&& settings, TakePhotoCallback&& handler)
{
    RefPtr proxy = m_proxies.get(sourceID);
    if (!proxy) {
        handler(std::unexpected<String>("Device not available"_s));
        return;
    }

    proxy->takePhoto(WTF::move(settings))->whenSettled(RunLoop::mainSingleton(), WTF::move(handler));
}



void UserMediaCaptureManagerProxy::getPhotoCapabilities(RealtimeMediaSourceIdentifier sourceID, GetPhotoCapabilitiesCallback&& handler)
{
    RefPtr proxy = m_proxies.get(sourceID);
    if (!proxy) {
        handler(std::unexpected<String>("Device not available"_s));
        return;
    }

    proxy->getPhotoCapabilities()->whenSettled(RunLoop::mainSingleton(), WTF::move(handler));
}

void UserMediaCaptureManagerProxy::getPhotoSettings(RealtimeMediaSourceIdentifier sourceID, GetPhotoSettingsCallback&& handler)
{
    RefPtr proxy = m_proxies.get(sourceID);
    if (!proxy) {
        handler(std::unexpected<String>("Device not available"_s));
        return;
    }

    proxy->getPhotoSettings()->whenSettled(RunLoop::mainSingleton(), [handler = WTF::move(handler)] (auto&& result) mutable {
        handler(WTF::move(result));
    });
}

void UserMediaCaptureManagerProxy::endProducingData(RealtimeMediaSourceIdentifier sourceID)
{
#if !PLATFORM(COCOA)
    if (waitForPendingSource(sourceID, [this, sourceID] { endProducingData(sourceID); }))
        return;
#endif
    if (RefPtr proxy = m_proxies.get(sourceID))
        proxy->end();
}

void UserMediaCaptureManagerProxy::setShouldApplyRotation(RealtimeMediaSourceIdentifier sourceID)
{
#if !PLATFORM(COCOA)
    if (waitForPendingSource(sourceID, [this, sourceID] { setShouldApplyRotation(sourceID); }))
        return;
#endif
    if (RefPtr proxy = m_proxies.get(sourceID))
        proxy->setShouldApplyRotation();
}

void UserMediaCaptureManagerProxy::setIsInBackground(RealtimeMediaSourceIdentifier sourceID, bool isInBackground)
{
    if (RefPtr proxy = m_proxies.get(sourceID))
        proxy->setIsInBackground(isInBackground);
}

void UserMediaCaptureManagerProxy::clear()
{
#if !PLATFORM(COCOA)
    m_pendingSources.clear();
#endif
    m_proxies.clear();
}

void UserMediaCaptureManagerProxy::close()
{
#if !PLATFORM(COCOA)
    m_pendingSources.clear();
#endif
    auto proxies = std::exchange(m_proxies, { });
    for (auto& proxy : borrow(proxies).values())
        proxy->stop();
}

void UserMediaCaptureManagerProxy::setOrientation(WebCore::IntDegrees orientation)
{
    m_orientationNotifier.orientationChanged(orientation);
}

void UserMediaCaptureManagerProxy::rotationAngleForCaptureDeviceChanged(const String& persistentId, WebCore::VideoFrameRotation rotation)
{
    m_orientationNotifier.rotationAngleForCaptureDeviceChanged(persistentId, rotation);
}

bool UserMediaCaptureManagerProxy::hasSourceProxies() const
{
#if !PLATFORM(COCOA)
    if (!m_pendingSources.isEmpty())
        return true;
#endif
    return !m_proxies.isEmpty();
}

std::optional<SharedPreferencesForWebProcess> UserMediaCaptureManagerProxy::sharedPreferencesForWebProcess() const
{
    return m_connectionProxy->sharedPreferencesForWebProcess();
}

}

#undef MESSAGE_CHECK_COMPLETION
#undef MESSAGE_CHECK

#endif
