/*
 * Copyright (C) 2020-2022 Apple Inc. All rights reserved.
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
#include "RemoteRealtimeAudioSource.h"

// Glass: also the stand-in for a microphone opened in the GPU process on Windows (GStreamer).
#if (PLATFORM(COCOA) || (PLATFORM(WIN) && USE(GSTREAMER))) && ENABLE(MEDIA_STREAM)

#include "GPUProcessConnection.h"
#if PLATFORM(COCOA)
#include "UserMediaCaptureManager.h"
#else
// Glass: this folder's UserMediaCaptureManager.h is Cocoa-only; the GStreamer port's is in WebProcess/glib.
#include "../glib/UserMediaCaptureManager.h"
#include "Logging.h"
#include <WebCore/GStreamerAudioData.h>
#include <WebCore/GStreamerAudioStreamDescription.h>
#include <WebCore/GStreamerCommon.h>
#endif
#include "UserMediaCaptureManagerProxyMessages.h"
#include "WebProcess.h"

namespace WebKit {
using namespace WebCore;

Ref<RealtimeMediaSource> RemoteRealtimeAudioSource::create(const CaptureDevice& device, const MediaConstraints* constraints, MediaDeviceHashSalts&& hashSalts, UserMediaCaptureManager& manager, bool shouldCaptureInGPUProcess, std::optional<PageIdentifier> pageIdentifier)
{
    auto source = adoptRef(*new RemoteRealtimeAudioSource(RealtimeMediaSourceIdentifier::generate(), device, constraints, WTF::move(hashSalts), manager, shouldCaptureInGPUProcess, pageIdentifier));
    manager.addSource(source.copyRef());
    protect(manager.remoteCaptureSampleManager())->addSource(source.copyRef());
    source->createRemoteMediaSource();
    return source;
}

RemoteRealtimeAudioSource::RemoteRealtimeAudioSource(RealtimeMediaSourceIdentifier identifier, const CaptureDevice& device, const MediaConstraints* constraints, MediaDeviceHashSalts&& hashSalts, UserMediaCaptureManager& manager, bool shouldCaptureInGPUProcess, std::optional<PageIdentifier> pageIdentifier)
    : RemoteRealtimeMediaSource(identifier, device, constraints, WTF::move(hashSalts), manager, shouldCaptureInGPUProcess, pageIdentifier)
{
    ASSERT(device.type() == CaptureDevice::DeviceType::Microphone);
}

RemoteRealtimeAudioSource::~RemoteRealtimeAudioSource() = default;

#if PLATFORM(COCOA)
void RemoteRealtimeAudioSource::remoteAudioSamplesAvailable(const MediaTime& time, const PlatformAudioData& data, const AudioStreamDescription& description, size_t size)
{
    ASSERT(!isMainRunLoop());
    audioSamplesAvailable(time, data, description, size);
}
#else
void RemoteRealtimeAudioSource::remoteAudioSamplesAvailable(std::span<const uint8_t> samples, String&& caps, const MediaTime& presentationTime, GstClockTime minLatency, GstClockTime maxLatency)
{
    ASSERT(!isMainRunLoop());

    // The format rarely changes: parse it only then.
    if (caps != m_capsString) {
        m_capsString = WTF::move(caps);
        m_caps = adoptGRef(gst_caps_from_string(makeUTF8CString(m_capsString).legacyCStringPointer()));
        // The consumers cut the samples at arbitrary frame counts, which only works for interleaved ones.
        if (!m_caps || !gst_audio_info_from_caps(&m_info, m_caps.get()) || GST_AUDIO_INFO_LAYOUT(&m_info) != GST_AUDIO_LAYOUT_INTERLEAVED || GST_AUDIO_INFO_BPF(&m_info) <= 0 || GST_AUDIO_INFO_RATE(&m_info) <= 0) {
            RELEASE_LOG_ERROR(WebRTC, "Dropping microphone samples in an unusable format for source %llu", identifier().toUInt64());
            m_caps = nullptr;
        }
    }

    m_minLatency = minLatency;
    m_maxLatency = maxLatency;

    if (!m_caps || samples.empty() || samples.size() % GST_AUDIO_INFO_BPF(&m_info))
        return;

    // The samples are the message's own, so copy them.
    auto buffer = adoptGRef(gst_buffer_new_memdup(samples.data(), samples.size()));
    if (!buffer)
        return;
    size_t numberOfFrames = samples.size() / GST_AUDIO_INFO_BPF(&m_info);
    if (presentationTime.isValid())
        GST_BUFFER_PTS(buffer.get()) = toGstClockTime(presentationTime);
    GST_BUFFER_DURATION(buffer.get()) = gst_util_uint64_scale(numberOfFrames, GST_SECOND, GST_AUDIO_INFO_RATE(&m_info));
    GST_BUFFER_FLAG_SET(buffer.get(), GST_BUFFER_FLAG_LIVE);

    GStreamerAudioData data(adoptGRef(gst_sample_new(buffer.get(), m_caps.get(), nullptr, nullptr)), m_info);
    GStreamerAudioStreamDescription description(m_info);
    audioSamplesAvailable(presentationTime, data, description, numberOfFrames);
}

std::pair<GstClockTime, GstClockTime> RemoteRealtimeAudioSource::queryCaptureLatency() const
{
    // Room for the way from the GPU process, so that a pipeline playing the track doesn't get its samples late.
    static constexpr GstClockTime transportLatency = 10 * GST_MSECOND;

    GstClockTime minLatency = m_minLatency;
    GstClockTime maxLatency = m_maxLatency;
    if (GST_CLOCK_TIME_IS_VALID(minLatency))
        minLatency += transportLatency;
    if (GST_CLOCK_TIME_IS_VALID(maxLatency))
        maxLatency += transportLatency;
    return { minLatency, maxLatency };
}
#endif

void RemoteRealtimeAudioSource::setIsInBackground(bool value)
{
    Ref { connection() }->send(Messages::UserMediaCaptureManagerProxy::SetIsInBackground { identifier(), value }, 0);
}

#if PLATFORM(COCOA)
void RemoteRealtimeAudioSource::setDescription(const WebCore::CAAudioStreamDescription& description)
{
    m_description = description;
}

const WebCore::AudioStreamDescription* RemoteRealtimeAudioSource::audioStreamDescription() const
{
    if (!m_description)
        return nullptr;

    return &m_description.value();
}
#endif

}

#endif
