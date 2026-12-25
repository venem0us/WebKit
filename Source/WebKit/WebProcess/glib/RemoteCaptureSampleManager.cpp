/*
 * Copyright (C) 2020-2025 Apple Inc. All rights reserved.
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
#include "RemoteCaptureSampleManager.h"

#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(MEDIA_STREAM)

#include "../cocoa/RemoteRealtimeAudioSource.h"
#include "../cocoa/RemoteRealtimeVideoSource.h"
#include "Logging.h"
#include "RemoteCaptureSampleManagerMessages.h"
#include "UserMediaCaptureManager.h"
#include <WebCore/GStreamerCommon.h>
#include <WebCore/VideoFrameGStreamer.h>
#include <gst/video/video.h>
#include <wtf/CheckedArithmetic.h>
#include <wtf/TZoneMallocInlines.h>
#include <wtf/text/StringView.h>

namespace WebKit {
using namespace WebCore;

WTF_MAKE_TZONE_ALLOCATED_IMPL(RemoteCaptureSampleManager);

RemoteCaptureSampleManager::RemoteCaptureSampleManager(UserMediaCaptureManager& manager)
    : m_manager(manager)
    , m_queue(WorkQueue::create("RemoteCaptureSampleManager"_s, WorkQueue::QOS::UserInteractive))
{
}

RemoteCaptureSampleManager::~RemoteCaptureSampleManager()
{
    ASSERT(!m_connection);
}

void RemoteCaptureSampleManager::ref() const
{
    m_manager->ref();
}

void RemoteCaptureSampleManager::deref() const
{
    m_manager->deref();
}

void RemoteCaptureSampleManager::stopListeningForIPC()
{
    setConnection(nullptr);
}

void RemoteCaptureSampleManager::setConnection(RefPtr<IPC::Connection>&& connection)
{
    ASSERT(isMainRunLoop());
    if (m_connection == connection)
        return;

    if (RefPtr oldConnection = m_connection)
        oldConnection->removeWorkQueueMessageReceiver(Messages::RemoteCaptureSampleManager::messageReceiverName());

    m_connection = WTF::move(connection);

    if (RefPtr newConnection = m_connection)
        newConnection->addWorkQueueMessageReceiver(Messages::RemoteCaptureSampleManager::messageReceiverName(), m_queue, *this);
}

void RemoteCaptureSampleManager::addSource(Ref<RemoteRealtimeAudioSource>&& source)
{
    ASSERT(isMainRunLoop());
    // As for cameras below: samples are rebuilt with GStreamer on m_queue.
    ensureGStreamerInitialized();
    setConnection(Ref { source->connection() });

    m_queue->dispatch([this, protectedThis = Ref { *this }, source = WTF::move(source)]() mutable {
        auto identifier = source->identifier();
        ASSERT(!m_audioSources.contains(identifier));
        m_audioSources.add(identifier, WTF::move(source));
    });
}

void RemoteCaptureSampleManager::addSource(Ref<RemoteRealtimeVideoSource>&& source)
{
    ASSERT(isMainRunLoop());
    // Frames from the GPU process are rebuilt with GStreamer on m_queue (gst_caps_from_string and friends).
    // When the camera is captured in the GPU process, nothing else may have initialized GStreamer in this
    // process yet, and using it uninitialized crashes. Initialize it here, on the main thread, before the
    // source can receive any frame.
    ensureGStreamerInitialized();
    setConnection(Ref { source->connection() });

    m_queue->dispatch([this, protectedThis = Ref { *this }, source = WTF::move(source)]() mutable {
        auto identifier = source->identifier();
        ASSERT(!m_videoSources.contains(identifier));
        m_videoSources.add(identifier, WTF::move(source));
    });
}

void RemoteCaptureSampleManager::removeSource(RealtimeMediaSourceIdentifier identifier)
{
    ASSERT(isMainRunLoop());
    m_queue->dispatch([this, protectedThis = Ref { *this }, identifier] {
        m_audioSources.remove(identifier);
        m_videoSources.remove(identifier);
    });
}

void RemoteCaptureSampleManager::didUpdateSourceConnection(IPC::Connection& connection)
{
    ASSERT(isMainRunLoop());
    setConnection(&connection);
}

void RemoteCaptureSampleManager::audioSamplesAvailableGStreamer(RealtimeMediaSourceIdentifier identifier, std::span<const uint8_t> samples, String&& caps, MediaTime presentationTime, uint64_t minLatency, uint64_t maxLatency)
{
    RELEASE_ASSERT(!isMainRunLoop());

    auto iterator = m_audioSources.find(identifier);
    if (iterator == m_audioSources.end()) {
        RELEASE_LOG_ERROR(WebRTC, "Unable to find source %llu for audioSamplesAvailableGStreamer", identifier.toUInt64());
        return;
    }
    Ref { iterator->value }->remoteAudioSamplesAvailable(samples, WTF::move(caps), presentationTime, minLatency, maxLatency);
}

// Each plane must lie inside the frame's shared memory before GStreamer reads it.
static bool planesFitInFrameData(const GstVideoInfo& info, const std::array<uint64_t, 4>& planeOffsets, const std::array<int32_t, 4>& planeStrides, size_t dataSize)
{
    auto planeCount = GST_VIDEO_INFO_N_PLANES(&info);
    if (!planeCount || planeCount > planeOffsets.size())
        return false;

    for (unsigned plane = 0; plane < planeCount; ++plane) {
        int components[GST_VIDEO_MAX_COMPONENTS];
        gst_video_format_info_component(info.finfo, plane, components);
        if (components[0] < 0 || planeStrides[plane] <= 0)
            return false;
        uint64_t rows = GST_VIDEO_INFO_COMP_HEIGHT(&info, components[0]);
        auto planeSize = CheckedUint64(rows) * static_cast<uint64_t>(planeStrides[plane]);
        auto planeEnd = planeSize + planeOffsets[plane];
        if (planeEnd.hasOverflowed() || planeEnd.value() > dataSize)
            return false;
    }
    return true;
}

void RemoteCaptureSampleManager::videoFrameAvailableGStreamer(RealtimeMediaSourceIdentifier identifier, SharedMemory::Handle&& frameData, String&& caps, std::array<uint64_t, 4>&& planeOffsets, std::array<int32_t, 4>&& planeStrides, VideoFrameRotation rotation, bool mirrored, MediaTime presentationTime, VideoFrameTimeMetadata metadata)
{
    RELEASE_ASSERT(!isMainRunLoop());

    // Map first, so the frame's memory is released even when it is dropped.
    RefPtr memory = SharedMemory::map(WTF::move(frameData), SharedMemory::Protection::ReadOnly);

    auto iterator = m_videoSources.find(identifier);
    if (iterator == m_videoSources.end()) {
        RELEASE_LOG_ERROR(WebRTC, "Unable to find source %llu for videoFrameAvailableGStreamer", identifier.toUInt64());
        return;
    }
    if (!memory)
        return;

    auto gstCaps = adoptGRef(gst_caps_from_string(makeUTF8CString(caps).legacyCStringPointer()));
    GstVideoInfo info;
    if (!gstCaps || !gst_video_info_from_caps(&info, gstCaps.get()) || !planesFitInFrameData(info, planeOffsets, planeStrides, memory->size())) {
        RELEASE_LOG_ERROR(WebRTC, "Dropping a camera frame with an unusable layout for source %llu", identifier.toUInt64());
        return;
    }

    // The buffer keeps the mapping alive and reads it in place.
    auto dataSize = memory->size();
    auto* data = const_cast<uint8_t*>(memory->span().data());
    auto* leakedMemory = memory.leakRef();
    auto buffer = adoptGRef(gst_buffer_new_wrapped_full(GST_MEMORY_FLAG_READONLY, data, dataSize, 0, dataSize, leakedMemory, [](gpointer memory) {
        static_cast<SharedMemory*>(memory)->deref();
    }));

    gsize offsets[GST_VIDEO_MAX_PLANES] { };
    gint strides[GST_VIDEO_MAX_PLANES] { };
    for (unsigned plane = 0; plane < GST_VIDEO_INFO_N_PLANES(&info); ++plane) {
        offsets[plane] = planeOffsets[plane];
        strides[plane] = planeStrides[plane];
    }
    gst_buffer_add_video_meta_full(buffer.get(), GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_INFO_FORMAT(&info), GST_VIDEO_INFO_WIDTH(&info), GST_VIDEO_INFO_HEIGHT(&info), GST_VIDEO_INFO_N_PLANES(&info), offsets, strides);
    if (presentationTime.isValid())
        GST_BUFFER_PTS(buffer.get()) = toGstClockTime(presentationTime);

    auto sample = adoptGRef(gst_sample_new(buffer.get(), gstCaps.get(), nullptr, nullptr));
    VideoFrameGStreamer::CreateOptions options(IntSize(GST_VIDEO_INFO_WIDTH(&info), GST_VIDEO_INFO_HEIGHT(&info)));
    options.presentationTime = presentationTime;
    options.rotation = rotation;
    options.isMirrored = mirrored;
    options.timeMetadata = metadata;
    Ref videoFrame = VideoFrameGStreamer::create(WTF::move(sample), options);

    Ref { iterator->value }->remoteVideoFrameAvailable(videoFrame.get(), metadata);
}

} // namespace WebKit

#endif
