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

#include "config.h"
#include "UserMediaCaptureManager.h"

#if USE(GLIB) && ENABLE(MEDIA_STREAM)

#include "UserMediaCaptureManagerMessages.h"
#include "WebProcess.h"
#include <WebCore/CaptureDeviceWithCapabilities.h>
#include <WebCore/MediaConstraintType.h>
#include <WebCore/MediaDeviceHashSalts.h>
#include <WebCore/MediaStreamRequest.h>
#include <WebCore/RealtimeMediaSourceCapabilities.h>
#include <WebCore/RealtimeMediaSourceSettings.h>
#include <wtf/TZoneMallocInlines.h>

#if PLATFORM(WIN) && USE(GSTREAMER)
#include "../cocoa/RemoteRealtimeAudioSource.h"
#include "../cocoa/RemoteRealtimeVideoSource.h"
#include <WebCore/MockRealtimeMediaSourceCenter.h>
#endif

namespace WebKit {
using namespace WebCore;

WTF_MAKE_TZONE_ALLOCATED_IMPL(UserMediaCaptureManager);

UserMediaCaptureManager::UserMediaCaptureManager(WebProcess& process)
    : m_process(process)
#if PLATFORM(WIN) && USE(GSTREAMER)
    , m_audioFactory(*this)
    , m_videoFactory(*this)
    , m_remoteCaptureSampleManager(*this)
#endif
{
    process.addMessageReceiver(Messages::UserMediaCaptureManager::messageReceiverName(), *this);
}

UserMediaCaptureManager::~UserMediaCaptureManager()
{
#if PLATFORM(WIN) && USE(GSTREAMER)
    if (m_isAudioFactorySet)
        RealtimeMediaSourceCenter::singleton().unsetAudioCaptureFactory(m_audioFactory);
    if (m_isVideoFactorySet)
        RealtimeMediaSourceCenter::singleton().unsetVideoCaptureFactory(m_videoFactory);
    protect(remoteCaptureSampleManager())->stopListeningForIPC();
#endif
    m_process->removeMessageReceiver(Messages::UserMediaCaptureManager::messageReceiverName());
}

void UserMediaCaptureManager::ref() const
{
    m_process->ref();
}

void UserMediaCaptureManager::deref() const
{
    m_process->deref();
}

void UserMediaCaptureManager::validateUserMediaRequestConstraints(const WebCore::MediaStreamRequest& request, WebCore::MediaDeviceHashSalts&& deviceIdentifierHashSalts, WebCore::RealtimeMediaSourceCenter::ValidateHandler&& validateHandler)
{
    RealtimeMediaSourceCenter::singleton().validateRequestConstraints(WTF::move(validateHandler), request, WTF::move(deviceIdentifierHashSalts));
}

void UserMediaCaptureManager::getMediaStreamDevices(bool revealIdsAndLabels, GetMediaStreamDevicesCallback&& completionHandler)
{
    RealtimeMediaSourceCenter::singleton().getMediaStreamDevices([completionHandler = WTF::move(completionHandler), revealIdsAndLabels](auto&& devices) mutable {
        auto devicesWithCapabilities = WTF::compactMap(devices, [&](auto& device) -> std::optional<CaptureDeviceWithCapabilities> {
            RealtimeMediaSourceCapabilities deviceCapabilities;

            if (device.isInputDevice()) {
                auto capabilities = RealtimeMediaSourceCenter::singleton().getCapabilities(device);
                if (!capabilities)
                    return std::nullopt;

                if (revealIdsAndLabels)
                    deviceCapabilities = *capabilities;
            }

            return CaptureDeviceWithCapabilities { WTF::move(device), WTF::move(deviceCapabilities) };
        });

        completionHandler(WTF::move(devicesWithCapabilities));
    });
}

#if PLATFORM(WIN) && USE(GSTREAMER)
// Glass: microphones and cameras captured in the GPU process. Mirrors WebProcess/cocoa/UserMediaCaptureManager.cpp.
void UserMediaCaptureManager::setupCaptureProcesses(bool shouldCaptureAudioInGPUProcess, bool shouldCaptureVideoInGPUProcess)
{
    // The mock microphone and camera (tests) are then the GPU process's too: it gets mock devices from the UI process.
    if (shouldCaptureAudioInGPUProcess && !m_isAudioFactorySet) {
        MockRealtimeMediaSourceCenter::singleton().setMockAudioCaptureEnabled(false);
        RealtimeMediaSourceCenter::singleton().setAudioCaptureFactory(m_audioFactory);
        m_isAudioFactorySet = true;
    }
    if (shouldCaptureVideoInGPUProcess && !m_isVideoFactorySet) {
        MockRealtimeMediaSourceCenter::singleton().setMockVideoCaptureEnabled(false);
        RealtimeMediaSourceCenter::singleton().setVideoCaptureFactory(m_videoFactory);
        m_isVideoFactorySet = true;
    }
}

void UserMediaCaptureManager::addSource(Ref<RemoteRealtimeMediaSource>&& source)
{
    auto identifier = source->identifier();
    ASSERT(!m_sources.contains(identifier));
    m_sources.add(identifier, WTF::move(source));
}

void UserMediaCaptureManager::removeSource(RealtimeMediaSourceIdentifier identifier)
{
    ASSERT(m_sources.contains(identifier));
    m_sources.remove(identifier);
}

CaptureSourceOrError UserMediaCaptureManager::AudioFactory::createAudioCaptureSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* constraints, std::optional<PageIdentifier> pageIdentifier)
{
    constexpr bool shouldCaptureInGPUProcess = true;
    return RemoteRealtimeAudioSource::create(device, constraints, WTF::move(hashSalts), m_manager, shouldCaptureInGPUProcess, pageIdentifier);
}

CaptureSourceOrError UserMediaCaptureManager::VideoFactory::createVideoCaptureSource(const CaptureDevice& device, MediaDeviceHashSalts&& hashSalts, const MediaConstraints* constraints, std::optional<PageIdentifier> pageIdentifier)
{
    constexpr bool shouldCaptureInGPUProcess = true;
    return RemoteRealtimeVideoSource::create(device, constraints, WTF::move(hashSalts), m_manager, shouldCaptureInGPUProcess, pageIdentifier);
}

void UserMediaCaptureManager::sourceStopped(RealtimeMediaSourceIdentifier identifier, bool didFail)
{
    if (RefPtr source = m_sources.get(identifier))
        source->captureStopped(didFail);
}

void UserMediaCaptureManager::sourceMutedChanged(RealtimeMediaSourceIdentifier identifier, bool muted, bool interrupted)
{
    if (RefPtr source = m_sources.get(identifier))
        source->sourceMutedChanged(muted, interrupted);
}

void UserMediaCaptureManager::sourceSettingsChanged(RealtimeMediaSourceIdentifier identifier, RealtimeMediaSourceSettings&& settings)
{
    if (RefPtr source = m_sources.get(identifier))
        source->setSettings(WTF::move(settings));
}

void UserMediaCaptureManager::sourceConfigurationChanged(RealtimeMediaSourceIdentifier identifier, String&& persistentID, RealtimeMediaSourceSettings&& settings, RealtimeMediaSourceCapabilities&& capabilities)
{
    if (RefPtr source = m_sources.get(identifier))
        source->configurationChanged(WTF::move(persistentID), WTF::move(settings), WTF::move(capabilities));
}

void UserMediaCaptureManager::applyConstraintsSucceeded(RealtimeMediaSourceIdentifier identifier, RealtimeMediaSourceSettings&& settings)
{
    if (RefPtr source = m_sources.get(identifier))
        source->applyConstraintsSucceeded(WTF::move(settings));
}

void UserMediaCaptureManager::applyConstraintsFailed(RealtimeMediaSourceIdentifier identifier, MediaConstraintType invalidConstraint, String&& message)
{
    if (RefPtr source = m_sources.get(identifier))
        source->applyConstraintsFailed(invalidConstraint, WTF::move(message));
}
#endif

} // namespace WebKit

#endif
