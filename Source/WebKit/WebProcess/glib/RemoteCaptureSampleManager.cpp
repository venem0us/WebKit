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

#include "../cocoa/RemoteRealtimeVideoSource.h"
#include "UserMediaCaptureManager.h"
#include <wtf/TZoneMallocInlines.h>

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

    // FIXME (Glass S3 M1 item 6): move the frame message receiver from the old connection to the new one.
    m_connection = WTF::move(connection);
}

void RemoteCaptureSampleManager::addSource(Ref<RemoteRealtimeVideoSource>&& source)
{
    ASSERT(isMainRunLoop());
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
        m_videoSources.remove(identifier);
    });
}

void RemoteCaptureSampleManager::didUpdateSourceConnection(IPC::Connection& connection)
{
    ASSERT(isMainRunLoop());
    setConnection(&connection);
}

} // namespace WebKit

#endif
