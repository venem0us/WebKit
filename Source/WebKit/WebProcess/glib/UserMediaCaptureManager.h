/*
 * Copyright (C) 2020 Igalia S.L.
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

#pragma once

#if USE(GLIB) && ENABLE(MEDIA_STREAM)

#include "MessageReceiver.h"
#include "RealtimeMediaSourceCenterValidDevicesCoder.h"
#include "WebProcessSupplement.h"
#include <WebCore/RealtimeMediaSourceCenter.h>
#include <WebCore/RealtimeMediaSourceIdentifier.h>
#include <wtf/CheckedRef.h>
#include <wtf/CompletionHandler.h>
#include <wtf/TZoneMalloc.h>

#if PLATFORM(WIN) && USE(GSTREAMER)
#include "RemoteCaptureSampleManager.h"
#include <WebCore/CaptureDeviceManager.h>
#include <WebCore/RealtimeMediaSourceFactory.h>
#include <wtf/HashMap.h>
#endif

namespace WebCore {
class CaptureDevice;
struct CaptureDeviceWithCapabilities;
struct MediaDeviceHashSalts;
struct MediaStreamRequest;

enum class MediaConstraintType : uint8_t;
}

namespace WebKit {

class WebProcess;
#if PLATFORM(WIN) && USE(GSTREAMER)
class RemoteRealtimeMediaSource;
#endif

class UserMediaCaptureManager : public WebProcessSupplement, public IPC::MessageReceiver
#if PLATFORM(WIN) && USE(GSTREAMER)
    , public CanMakeCheckedPtr<UserMediaCaptureManager>
#endif
{
    WTF_MAKE_TZONE_ALLOCATED(UserMediaCaptureManager);
    WTF_MAKE_NONCOPYABLE(UserMediaCaptureManager);
#if PLATFORM(WIN) && USE(GSTREAMER)
    WTF_OVERRIDE_DELETE_FOR_CHECKED_PTR(UserMediaCaptureManager);
#endif
public:
    explicit UserMediaCaptureManager(WebProcess&);
    ~UserMediaCaptureManager();

    void ref() const final;
    void deref() const final;

    static ASCIILiteral supplementName() { return "UserMediaCaptureManager"_s; }

#if PLATFORM(WIN) && USE(GSTREAMER)
    // Glass: microphones and cameras can be captured in the GPU process (CaptureAudioInGPUProcessEnabled and
    // CaptureVideoInGPUProcessEnabled). Then this registers a factory whose sources are stand-ins
    // (RemoteRealtimeAudioSource and RemoteRealtimeVideoSource, from WebProcess/cocoa) for the GPU process's, as
    // WebProcess/cocoa/UserMediaCaptureManager does.
    void setupCaptureProcesses(bool shouldCaptureAudioInGPUProcess, bool shouldCaptureVideoInGPUProcess);

    // Messages about those sources arrive on the GPU process connection.
    void didReceiveMessageFromGPUProcess(IPC::Connection& connection, IPC::Decoder& decoder) { didReceiveMessage(connection, decoder); }

    void addSource(Ref<RemoteRealtimeMediaSource>&&);
    void removeSource(WebCore::RealtimeMediaSourceIdentifier);

    RemoteCaptureSampleManager& remoteCaptureSampleManager() LIFETIME_BOUND { return m_remoteCaptureSampleManager; }
    bool shouldUseGPUProcessRemoteFrames() const { return false; }
#endif

private:
#if PLATFORM(WIN) && USE(GSTREAMER)
    class AudioFactory : public WebCore::AudioCaptureFactory {
    public:
        explicit AudioFactory(UserMediaCaptureManager& manager) : m_manager(manager) { }

    private:
        WebCore::CaptureSourceOrError createAudioCaptureSource(const WebCore::CaptureDevice&, WebCore::MediaDeviceHashSalts&&, const WebCore::MediaConstraints*, std::optional<WebCore::PageIdentifier>) final;
        WebCore::CaptureDeviceManager& audioCaptureDeviceManager() final { return m_manager->m_noOpCaptureDeviceManager; }
        const Vector<WebCore::CaptureDevice>& speakerDevices() const final { return m_speakerDevices; }

        const CheckedRef<UserMediaCaptureManager> m_manager;
        Vector<WebCore::CaptureDevice> m_speakerDevices; // always empty, like NoOpCaptureDeviceManager's
    };

    class VideoFactory : public WebCore::VideoCaptureFactory {
    public:
        explicit VideoFactory(UserMediaCaptureManager& manager) : m_manager(manager) { }

    private:
        WebCore::CaptureSourceOrError createVideoCaptureSource(const WebCore::CaptureDevice&, WebCore::MediaDeviceHashSalts&&, const WebCore::MediaConstraints*, std::optional<WebCore::PageIdentifier>) final;
        WebCore::CaptureDeviceManager& videoCaptureDeviceManager() final { return m_manager->m_noOpCaptureDeviceManager; }

        const CheckedRef<UserMediaCaptureManager> m_manager;
    };

    // The GPU process lists the devices (GPUProcess::getMediaStreamDevices), so this one lists none.
    class NoOpCaptureDeviceManager : public WebCore::CaptureDeviceManager {
    private:
        const Vector<WebCore::CaptureDevice>& captureDevices() final { return m_emptyDevices; }
        Vector<WebCore::CaptureDevice> m_emptyDevices;
    };
#endif

    // IPC::MessageReceiver
    void didReceiveMessage(IPC::Connection&, IPC::Decoder&) final;

    // Messages::UserMediaCaptureManager
    void validateUserMediaRequestConstraints(const WebCore::MediaStreamRequest&, WebCore::MediaDeviceHashSalts&&, WebCore::RealtimeMediaSourceCenter::ValidateHandler&&);

    using GetMediaStreamDevicesCallback = CompletionHandler<void(Vector<WebCore::CaptureDeviceWithCapabilities>&&)>;
    void getMediaStreamDevices(bool revealIdsAndLabels, GetMediaStreamDevicesCallback&&);

#if PLATFORM(WIN) && USE(GSTREAMER)
    // Messages::UserMediaCaptureManager from the GPU process.
    void sourceStopped(WebCore::RealtimeMediaSourceIdentifier, bool didFail);
    void sourceMutedChanged(WebCore::RealtimeMediaSourceIdentifier, bool muted, bool interrupted);
    void sourceSettingsChanged(WebCore::RealtimeMediaSourceIdentifier, WebCore::RealtimeMediaSourceSettings&&);
    void sourceConfigurationChanged(WebCore::RealtimeMediaSourceIdentifier, String&&, WebCore::RealtimeMediaSourceSettings&&, WebCore::RealtimeMediaSourceCapabilities&&);
    void applyConstraintsSucceeded(WebCore::RealtimeMediaSourceIdentifier, WebCore::RealtimeMediaSourceSettings&&);
    void applyConstraintsFailed(WebCore::RealtimeMediaSourceIdentifier, WebCore::MediaConstraintType, String&&);
#endif

    const CheckedRef<WebProcess> m_process;
#if PLATFORM(WIN) && USE(GSTREAMER)
    HashMap<WebCore::RealtimeMediaSourceIdentifier, Ref<RemoteRealtimeMediaSource>> m_sources;
    NoOpCaptureDeviceManager m_noOpCaptureDeviceManager;
    AudioFactory m_audioFactory;
    VideoFactory m_videoFactory;
    RemoteCaptureSampleManager m_remoteCaptureSampleManager;
    bool m_isAudioFactorySet { false };
    bool m_isVideoFactorySet { false };
#endif
};

} // namespace WebKit

#endif
