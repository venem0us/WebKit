/*
 * Copyright (C) 2022 Apple Inc. All rights reserved.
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
#include "RemoteRealtimeMediaSource.h"

// Glass: also the stand-in for a camera opened in the GPU process on Windows (GStreamer).
#if (PLATFORM(COCOA) || (PLATFORM(WIN) && USE(GSTREAMER))) && ENABLE(MEDIA_STREAM)

#include "GPUProcessConnection.h"
#if PLATFORM(COCOA)
#include "UserMediaCaptureManager.h"
#else
// Glass: this folder's UserMediaCaptureManager.h is Cocoa-only; the GStreamer port's is in WebProcess/glib.
#include "../glib/UserMediaCaptureManager.h"
#endif
#include "WebProcess.h"
#include <WebCore/MediaConstraints.h>
#include <wtf/RunLoop.h>

namespace WebKit {
using namespace WebCore;

RemoteRealtimeMediaSource::RemoteRealtimeMediaSource(RealtimeMediaSourceIdentifier identifier, const CaptureDevice& device, const MediaConstraints* constraints, MediaDeviceHashSalts&& hashSalts, UserMediaCaptureManager& manager, bool shouldCaptureInGPUProcess, std::optional<PageIdentifier> pageIdentifier)
    : RealtimeMediaSource(device, WTF::move(hashSalts), pageIdentifier)
    , m_proxy(identifier, device, shouldCaptureInGPUProcess, constraints)
    , m_manager(manager)
{
}

RemoteRealtimeMediaSource::RemoteRealtimeMediaSource(RemoteRealtimeMediaSourceProxy&& proxy, MediaDeviceHashSalts&& hashSalts, UserMediaCaptureManager& manager, std::optional<PageIdentifier> pageIdentifier)
    : RealtimeMediaSource(proxy.device(), WTF::move(hashSalts), pageIdentifier)
    , m_proxy(WTF::move(proxy))
    , m_manager(manager)
{
}

RemoteRealtimeMediaSource::~RemoteRealtimeMediaSource() = default;

void RemoteRealtimeMediaSource::createRemoteMediaSource()
{
    // Watch the GPU process before asking it, not only once it has created the source: if it exits before replying,
    // gpuProcessConnectionDidClose() runs and asks the next one.
    if (m_proxy.shouldCaptureInGPUProcess())
        protect(WebProcess::singleton().ensureGPUProcessConnection())->addClient(*this);
    m_proxy.createRemoteMediaSource(deviceIDHashSalts(), *pageIdentifier(), [this, protectedThis = Ref { *this }, connection = Ref { m_proxy.connection() }](WebCore::CaptureSourceError&& error, WebCore::RealtimeMediaSourceSettings&& settings, WebCore::RealtimeMediaSourceCapabilities&& capabilities) {
        // The GPU process may have exited before it replied: the reply is then cancelled, and gpuProcessConnectionDidClose()
        // has already asked the next GPU process (or will). Ignore the stale reply instead of failing or registering
        // with a connection that is gone.
        if (m_proxy.shouldCaptureInGPUProcess() && (connection.ptr() != &m_proxy.connection() || !connection->isValid())) {
            // A connection whose GPU process never initialized is invalidated without being closed, so its clients
            // (this source included) are not told until the GPU process connection is next asked for. Ask for it, so
            // that the connection is closed and gpuProcessConnectionDidClose() asks the next GPU process.
            if (connection.ptr() == &m_proxy.connection()) {
                RunLoop::mainSingleton().dispatch([this, protectedThis = Ref { *this }, connection = connection.copyRef()] {
                    WebProcess::singleton().ensureGPUProcessConnection();
#if ENABLE(GPU_PROCESS)
                    // The connection can also have been dropped already without its clients being told (a late close
                    // of an earlier GPU process connection can do that). Then nothing will ask the next GPU process,
                    // and the track would stay live with no frames: ask it here. If gpuProcessConnectionDidClose()
                    // already ran, the source moved to a new connection and this does nothing.
                    if (connection.ptr() == &m_proxy.connection())
                        recreateAfterGPUProcessExit();
#endif
                });
            }
            return;
        }

        if (error) {
            m_proxy.didFail(WTF::move(error));
            return;
        }

        setSettings(WTF::move(settings));
        setCapabilities(WTF::move(capabilities));
        setName(m_settings.label());

        m_proxy.setAsReady();
#if ENABLE(GPU_PROCESS)
        m_gpuProcessExitsBeforeReady = 0;
#endif
    }, m_proxy.shouldCaptureInGPUProcess() && m_manager->shouldUseGPUProcessRemoteFrames());
}

void RemoteRealtimeMediaSource::setCapabilities(RealtimeMediaSourceCapabilities&& capabilities)
{
    m_capabilities = WTF::move(capabilities);
}

void RemoteRealtimeMediaSource::setSettings(RealtimeMediaSourceSettings&& settings)
{
    auto changed = m_settings.difference(settings);
    m_settings = WTF::move(settings);
    notifySettingsDidChangeObservers(changed);
}

Ref<RealtimeMediaSource::TakePhotoNativePromise> RemoteRealtimeMediaSource::takePhoto(PhotoSettings&& settings)
{
    return m_proxy.takePhoto(WTF::move(settings));
}

Ref<RealtimeMediaSource::PhotoCapabilitiesNativePromise> RemoteRealtimeMediaSource::getPhotoCapabilities()
{
    return m_proxy.getPhotoCapabilities();
}

Ref<RealtimeMediaSource::PhotoSettingsNativePromise> RemoteRealtimeMediaSource::getPhotoSettings()
{
    return m_proxy.getPhotoSettings();
}

void RemoteRealtimeMediaSource::configurationChanged(String&& persistentID, WebCore::RealtimeMediaSourceSettings&& settings, WebCore::RealtimeMediaSourceCapabilities&& capabilities)
{
    setPersistentId(WTF::move(persistentID));
    setSettings(WTF::move(settings));
    setCapabilities(WTF::move(capabilities));
    setName(m_settings.label());

    RealtimeMediaSource::configurationChanged();
}

void RemoteRealtimeMediaSource::applyConstraintsSucceeded(WebCore::RealtimeMediaSourceSettings&& settings)
{
    setSettings(WTF::move(settings));
    m_proxy.applyConstraintsSucceeded();
}

void RemoteRealtimeMediaSource::stopProducingData()
{
#if PLATFORM(COCOA)
    if (isAudio())
        protect(m_manager->remoteCaptureSampleManager())->audioSourceWillBeStopped(identifier());
#endif
    m_proxy.stopProducingData();
}

void RemoteRealtimeMediaSource::didEnd()
{
    if (m_proxy.isEnded())
        return;

    m_proxy.end();
    m_manager->removeSource(identifier());
    protect(m_manager->remoteCaptureSampleManager())->removeSource(identifier());
}

void RemoteRealtimeMediaSource::captureStopped(bool didFail)
{
    if (didFail) {
        captureFailed();
        return;
    }
    end();
}

void RemoteRealtimeMediaSource::applyConstraints(const MediaConstraints& constraints, ApplyConstraintsHandler&& callback)
{
    m_constraints = constraints;
    m_proxy.applyConstraints(constraints, WTF::move(callback));
}

#if ENABLE(GPU_PROCESS)
void RemoteRealtimeMediaSource::gpuProcessConnectionDidClose(GPUProcessConnection& connection)
{
    // An earlier connection closing late must not re-create the source a second time when it already uses a newer,
    // live connection (the reply handler above may have moved it there).
    if (&connection.connection() != &m_proxy.connection() && m_proxy.connection().isValid())
        return;
    recreateAfterGPUProcessExit();
}

void RemoteRealtimeMediaSource::recreateAfterGPUProcessExit()
{
    ASSERT(m_proxy.shouldCaptureInGPUProcess());
    if (isEnded())
        return;

    // If GPU processes keep exiting before they can create the source (a capture that crashes them), stop asking and
    // end the track, so the page is told instead of showing a live camera that sends nothing.
    if (!m_proxy.isReady() && ++m_gpuProcessExitsBeforeReady >= 3) {
        m_proxy.didFail({ "GPU process exited while starting the capture"_s, WebCore::MediaAccessDenialReason::HardwareError });
        captureFailed();
        return;
    }

    m_proxy.updateConnection();
    protect(m_manager->remoteCaptureSampleManager())->didUpdateSourceConnection(Ref { m_proxy.connection() });
    m_proxy.resetReady();
    createRemoteMediaSource();
    m_proxy.whenReady([this, protectedThis = Ref { *this }](auto&& error) {
        if (error && !isEnded())
            captureFailed();
    });

    m_proxy.failApplyConstraintCallbacks("GPU Process terminated"_s);
    if (m_constraints)
        m_proxy.applyConstraints(*m_constraints, [](auto) { });

    if (isProducingData())
        startProducingData();
    else if (isAudio() && !interrupted()) {
        // To be able to reenable voice detection, we have to restart the source.
        startProducingData();
        stopProducingData();
    }
}
#endif

}

#endif
