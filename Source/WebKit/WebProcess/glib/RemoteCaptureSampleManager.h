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

#pragma once

// Glass: the web-process end of cameras and microphones captured in the GPU process on Windows (GStreamer), the
// counterpart of WebProcess/cocoa/RemoteCaptureSampleManager.
#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(MEDIA_STREAM)

#include "Connection.h"
#include "WorkQueueMessageReceiver.h"
#include <WebCore/RealtimeMediaSourceIdentifier.h>
#include <WebCore/SharedMemory.h>
#include <WebCore/VideoFrame.h>
#include <WebCore/VideoFrameTimeMetadata.h>
#include <array>
#include <wtf/CheckedRef.h>
#include <wtf/HashMap.h>
#include <wtf/MediaTime.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/WorkQueue.h>

namespace WebKit {

class RemoteRealtimeAudioSource;
class RemoteRealtimeVideoSource;
class UserMediaCaptureManager;

class RemoteCaptureSampleManager : public IPC::WorkQueueMessageReceiver<WTF::DestructionThread::Any> {
    WTF_MAKE_TZONE_ALLOCATED(RemoteCaptureSampleManager);
    WTF_MAKE_NONCOPYABLE(RemoteCaptureSampleManager);
public:
    explicit RemoteCaptureSampleManager(UserMediaCaptureManager&);
    ~RemoteCaptureSampleManager();

    void ref() const final;
    void deref() const final;

    void stopListeningForIPC();

    void addSource(Ref<RemoteRealtimeAudioSource>&&);
    void addSource(Ref<RemoteRealtimeVideoSource>&&);
    void removeSource(WebCore::RealtimeMediaSourceIdentifier);
    void didUpdateSourceConnection(IPC::Connection&);

    // IPC::WorkQueueMessageReceiver.
    void didReceiveMessage(IPC::Connection&, IPC::Decoder&) final;

private:
    // Messages::RemoteCaptureSampleManager, on m_queue.
    void audioSamplesAvailableGStreamer(WebCore::RealtimeMediaSourceIdentifier, std::span<const uint8_t> samples, String&& caps, MediaTime presentationTime, uint64_t minLatency, uint64_t maxLatency);
    void videoFrameAvailableGStreamer(WebCore::RealtimeMediaSourceIdentifier, WebCore::SharedMemory::Handle&&, String&& caps, std::array<uint64_t, 4>&& planeOffsets, std::array<int32_t, 4>&& planeStrides, WebCore::VideoFrameRotation, bool mirrored, MediaTime presentationTime, WebCore::VideoFrameTimeMetadata);

    void setConnection(RefPtr<IPC::Connection>&&);

    const CheckedRef<UserMediaCaptureManager> m_manager;
    const Ref<WorkQueue> m_queue;
    RefPtr<IPC::Connection> m_connection;

    // Used on m_queue only, where samples and frames arrive.
    HashMap<WebCore::RealtimeMediaSourceIdentifier, Ref<RemoteRealtimeAudioSource>> m_audioSources;
    HashMap<WebCore::RealtimeMediaSourceIdentifier, Ref<RemoteRealtimeVideoSource>> m_videoSources;
};

} // namespace WebKit

#endif
