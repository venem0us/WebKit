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

// Glass: the web-process end of cameras captured in the GPU process on Windows (GStreamer). A video-only
// counterpart of WebProcess/cocoa/RemoteCaptureSampleManager: microphones are captured in the web process there.
#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(MEDIA_STREAM)

#include "Connection.h"
#include <WebCore/RealtimeMediaSourceIdentifier.h>
#include <wtf/CheckedRef.h>
#include <wtf/HashMap.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/WorkQueue.h>

namespace WebKit {

class RemoteRealtimeVideoSource;
class UserMediaCaptureManager;

class RemoteCaptureSampleManager {
    WTF_MAKE_TZONE_ALLOCATED(RemoteCaptureSampleManager);
    WTF_MAKE_NONCOPYABLE(RemoteCaptureSampleManager);
public:
    explicit RemoteCaptureSampleManager(UserMediaCaptureManager&);
    ~RemoteCaptureSampleManager();

    void ref() const;
    void deref() const;

    void stopListeningForIPC();

    void addSource(Ref<RemoteRealtimeVideoSource>&&);
    void removeSource(WebCore::RealtimeMediaSourceIdentifier);
    void didUpdateSourceConnection(IPC::Connection&);

private:
    void setConnection(RefPtr<IPC::Connection>&&);

    const CheckedRef<UserMediaCaptureManager> m_manager;
    const Ref<WorkQueue> m_queue;
    RefPtr<IPC::Connection> m_connection;

    // Used on m_queue only, where frames will arrive (FIXME (Glass S3 M1 item 6): receive them).
    HashMap<WebCore::RealtimeMediaSourceIdentifier, Ref<RemoteRealtimeVideoSource>> m_videoSources;
};

} // namespace WebKit

#endif
