/*
 * Copyright (C) 2026 Glass. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE AUTHORS OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

// Glass: plays the sound of a web process's pages, which can't open WASAPI themselves under a restricted token.
// Each stream is a ring of slots in memory the web process shares (WebCore::RemoteAudioRingHeader), played here by
// appsrc ! audioconvert ! audioresample ! the platform audio sink (or the device the page chose), from a feeder
// thread per stream. After a GPU process restart the web process opens its streams again with the same memory.

#if ENABLE(GPU_PROCESS) && PLATFORM(WIN) && USE(GSTREAMER)

#include "Connection.h"
#include "IPCSemaphore.h"
#include "MessageReceiver.h"
#include <WebCore/SharedMemory.h>
#include <memory>
#include <wtf/CompletionHandler.h>
#include <wtf/HashMap.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/ThreadSafeWeakPtr.h>

namespace WebKit {

class GPUConnectionToWebProcess;
class RemoteAudioOutput;

class RemoteAudioOutputManager : private IPC::MessageReceiver {
    WTF_MAKE_TZONE_ALLOCATED(RemoteAudioOutputManager);
    WTF_MAKE_NONCOPYABLE(RemoteAudioOutputManager);
public:
    explicit RemoteAudioOutputManager(GPUConnectionToWebProcess&);
    ~RemoteAudioOutputManager();

    void ref() const final;
    void deref() const final;

    void didReceiveMessageFromWebProcess(IPC::Connection& connection, IPC::Decoder& decoder) { didReceiveMessage(connection, decoder); }
    void close(); // the web process went away: stop every stream
    bool hasStreams() const { return !m_streams.isEmpty(); }

private:
    void didReceiveMessage(IPC::Connection&, IPC::Decoder&);

    void openStream(uint64_t streamID, String&& role, String&& deviceId, uint32_t sampleRate, uint32_t channels, uint32_t slotFrames, uint32_t slotCount, WebCore::SharedMemory::Handle&&, IPC::Semaphore&& wakeUp, CompletionHandler<void(bool)>&&);
    void setStreamDevice(uint64_t streamID, String&& deviceId);
    void closeStream(uint64_t streamID);

    HashMap<uint64_t, std::unique_ptr<RemoteAudioOutput>> m_streams;
    ThreadSafeWeakPtr<GPUConnectionToWebProcess> m_gpuConnectionToWebProcess;
};

} // namespace WebKit

#endif // ENABLE(GPU_PROCESS) && PLATFORM(WIN) && USE(GSTREAMER)
