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

#include "config.h"
#include "RemoteAudioOutputChannelProxy.h"

#if ENABLE(GPU_PROCESS) && PLATFORM(WIN) && USE(GSTREAMER)

#include "GPUProcessConnection.h"
#include "IPCSemaphore.h"
#include "Logging.h"
#include "RemoteAudioOutputManagerMessages.h"
#include "WebProcess.h"
#include <WebCore/GStreamerRemoteAudioSink.h>
#include <WebCore/SharedMemory.h>

namespace WebKit {
using namespace WebCore;

class RemoteAudioOutputStreamProxy final : public RemoteAudioOutputStream {
public:
    static Ref<RemoteAudioOutputStreamProxy> create(Ref<IPC::Connection>&& connection, uint64_t streamID, Ref<SharedMemory>&& memory)
    {
        return adoptRef(*new RemoteAudioOutputStreamProxy(WTF::move(connection), streamID, WTF::move(memory)));
    }

    ~RemoteAudioOutputStreamProxy() { close(); }

    IPC::Semaphore& wakeUp() { return m_wakeUp; }
    void setFailed() { m_failed = true; }

private:
    RemoteAudioOutputStreamProxy(Ref<IPC::Connection>&& connection, uint64_t streamID, Ref<SharedMemory>&& memory)
        : m_connection(WTF::move(connection))
        , m_streamID(streamID)
        , m_memory(WTF::move(memory))
    {
    }

    std::span<uint8_t> memory() final { return m_memory->mutableSpan(); }
    bool waitForWakeUp(Seconds timeout) final { return m_wakeUp.waitFor(timeout); }
    bool hasFailed() const final { return m_failed; }
    void close() final
    {
        if (m_closed.exchange(true))
            return;
        m_connection->send(Messages::RemoteAudioOutputManager::CloseStream(m_streamID), 0);
    }

    const Ref<IPC::Connection> m_connection;
    const uint64_t m_streamID;
    const Ref<SharedMemory> m_memory;
    IPC::Semaphore m_wakeUp;
    std::atomic<bool> m_failed { false };
    std::atomic<bool> m_closed { false };
};

class RemoteAudioOutputChannelProxy final : public RemoteAudioOutputChannel {
public:
    static Ref<RemoteAudioOutputChannelProxy> create(Ref<IPC::Connection>&& connection) { return adoptRef(*new RemoteAudioOutputChannelProxy(WTF::move(connection))); }

private:
    explicit RemoteAudioOutputChannelProxy(Ref<IPC::Connection>&& connection)
        : m_connection(WTF::move(connection))
    {
    }

    // Any thread (GStreamer acquires ring buffers on streaming threads). Nothing waits for the GPU process: if it
    // can't play the stream, the reply marks it failed and the sink goes on in silence.
    RefPtr<RemoteAudioOutputStream> open(const RemoteAudioOutputParameters& parameters) final
    {
        if (!parameters.isValid())
            return nullptr;
        auto memory = SharedMemory::allocate(parameters.memorySize());
        if (!memory)
            return nullptr;
        zeroSpan(memory->mutableSpan());
        auto handle = memory->createHandle(SharedMemory::Protection::ReadWrite);
        if (!handle)
            return nullptr;

        static std::atomic<uint64_t> lastStreamID { 0 };
        uint64_t streamID = ++lastStreamID;
        auto stream = RemoteAudioOutputStreamProxy::create(m_connection.copyRef(), streamID, memory.releaseNonNull());
        IPC::Semaphore wakeUp { stream->wakeUp().win32Handle() };
        m_connection->sendWithAsyncReply(Messages::RemoteAudioOutputManager::OpenStream(streamID, parameters.role, parameters.deviceId, parameters.sampleRate, parameters.channels, parameters.slotFrames, parameters.slotCount, WTF::move(*handle), WTF::move(wakeUp)), [stream](bool opened) {
            if (!opened) {
                RELEASE_LOG_ERROR(Media, "RemoteAudioOutputChannelProxy: the GPU process couldn't play a stream");
                stream->setFailed();
            }
        });
        return stream;
    }

    const Ref<IPC::Connection> m_connection;
};

void installRemoteAudioOutputIfEnabled()
{
    auto* enabled = getenv("GLASS_REMOTE_AUDIO");
    if (!enabled || strcmp(enabled, "1"))
        return;
    setRemoteAudioOutputChannelFactory([]() -> RefPtr<RemoteAudioOutputChannel> {
        // A sink made after the GPU process restarted gets the new connection. Streams of the old one go silent
        // (reconnecting them is M1 of docs\audio-gpu-process-plan.md).
        return RemoteAudioOutputChannelProxy::create(Ref { WebProcess::singleton().ensureGPUProcessConnection().connection() });
    });
}

} // namespace WebKit

#endif
