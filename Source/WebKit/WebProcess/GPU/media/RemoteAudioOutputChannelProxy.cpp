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
#include <wtf/Lock.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/RunLoop.h>
#include <wtf/ThreadSafeWeakHashSet.h>

namespace WebKit {
using namespace WebCore;

// The GPU process connection new streams open on. Set on the main thread (a sink is made there, and a GPU process
// restart is handled there); read on GStreamer's streaming threads, where ring buffers are acquired.
static Lock connectionLock;
static RefPtr<IPC::Connection>& currentConnection() WTF_REQUIRES_LOCK(connectionLock)
{
    static NeverDestroyed<RefPtr<IPC::Connection>> connection;
    return connection.get();
}

// Every stream not yet destroyed, to open again in a new GPU process.
static ThreadSafeWeakHashSet<RemoteAudioOutputStream>& liveStreams()
{
    static NeverDestroyed<ThreadSafeWeakHashSet<RemoteAudioOutputStream>> streams;
    return streams.get();
}

static void reopenStreamsSoon();

class RemoteAudioOutputStreamProxy final : public RemoteAudioOutputStream {
public:
    static Ref<RemoteAudioOutputStreamProxy> create(uint64_t streamID, const RemoteAudioOutputParameters& parameters, Ref<SharedMemory>&& memory)
    {
        return adoptRef(*new RemoteAudioOutputStreamProxy(streamID, parameters, WTF::move(memory)));
    }

    ~RemoteAudioOutputStreamProxy() { close(); }

    // Any thread. Opens the stream on `connection`, unless it is closed or already open there. Used for the first
    // open and, after a GPU process restart, to open it again with the same memory: the new GPU process carries on
    // from the position in it, and the web side's ring buffer only sees a pause.
    void openOn(IPC::Connection& connection)
    {
        String deviceId;
        {
            Locker locker { m_lock };
            if (m_closed || m_connection == &connection)
                return;
            m_connection = &connection;
            deviceId = m_deviceId.isolatedCopy();
        }
        auto handle = m_memory->createHandle(SharedMemory::Protection::ReadWrite);
        if (!handle) {
            m_failed = true;
            return;
        }
        m_failed = false;
        IPC::Semaphore wakeUp { m_wakeUp.win32Handle() };
        connection.sendWithAsyncReply(Messages::RemoteAudioOutputManager::OpenStream(m_streamID, m_role.isolatedCopy(), WTF::move(deviceId), m_sampleRate, m_channels, m_slotFrames, m_slotCount, WTF::move(*handle), WTF::move(wakeUp)),
            [weakThis = ThreadSafeWeakPtr { *this }, connection = Ref { connection }](bool opened) {
                if (opened)
                    return;
                RefPtr protectedThis = weakThis.get();
                // A refusal from a connection this stream has left, or from one that has closed, doesn't count: a
                // closing GPU process cancels its replies with false (the connection is already invalid by then),
                // before the stream moves to the new GPU process, which reopens it.
                if (!protectedThis || !connection->isValid() || !protectedThis->isOpenOn(connection))
                    return;
                RELEASE_LOG_ERROR(Media, "RemoteAudioOutputChannelProxy: the GPU process couldn't play a stream");
                protectedThis->m_failed = true;
            });
    }

    bool isClosed() const
    {
        Locker locker { m_lock };
        return m_closed;
    }

private:
    RemoteAudioOutputStreamProxy(uint64_t streamID, const RemoteAudioOutputParameters& parameters, Ref<SharedMemory>&& memory)
        : m_streamID(streamID)
        , m_role(parameters.role.isolatedCopy())
        , m_sampleRate(parameters.sampleRate)
        , m_channels(parameters.channels)
        , m_slotFrames(parameters.slotFrames)
        , m_slotCount(parameters.slotCount)
        , m_memory(WTF::move(memory))
        , m_deviceId(parameters.deviceId.isolatedCopy())
    {
    }

    bool isOpenOn(IPC::Connection& connection) const
    {
        Locker locker { m_lock };
        return m_connection == &connection;
    }

    std::span<uint8_t> memory() final { return m_memory->mutableSpan(); }
    bool waitForWakeUp(Seconds timeout) final { return m_wakeUp.waitFor(timeout); }
    bool hasFailed() const final { return m_failed; }

    void setDevice(const String& deviceId) final
    {
        RefPtr<IPC::Connection> connection;
        {
            Locker locker { m_lock };
            if (m_closed)
                return;
            m_deviceId = deviceId.isolatedCopy();
            connection = m_connection;
        }
        // Not open yet (or between GPU processes): the open carries the new device.
        if (connection)
            connection->send(Messages::RemoteAudioOutputManager::SetStreamDevice(m_streamID, deviceId), 0);
    }

    void close() final
    {
        RefPtr<IPC::Connection> connection;
        {
            Locker locker { m_lock };
            if (m_closed)
                return;
            m_closed = true;
            connection = std::exchange(m_connection, nullptr);
        }
        if (connection)
            connection->send(Messages::RemoteAudioOutputManager::CloseStream(m_streamID), 0);
    }

    const uint64_t m_streamID;
    const String m_role;
    const uint32_t m_sampleRate;
    const uint32_t m_channels;
    const uint32_t m_slotFrames;
    const uint32_t m_slotCount;
    const Ref<SharedMemory> m_memory;
    IPC::Semaphore m_wakeUp;
    std::atomic<bool> m_failed { false };

    mutable Lock m_lock;
    RefPtr<IPC::Connection> m_connection WTF_GUARDED_BY_LOCK(m_lock);
    String m_deviceId WTF_GUARDED_BY_LOCK(m_lock);
    bool m_closed WTF_GUARDED_BY_LOCK(m_lock) { false };
};

// Follows the GPU process: tells new streams which connection to use and, when the GPU process ends (crash,
// driver reset, a test killing it), opens every live stream again in a new one. Main thread.
class RemoteAudioOutputReconnector final : public GPUProcessConnection::Client, public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<RemoteAudioOutputReconnector> {
public:
    WTF_ABSTRACT_THREAD_SAFE_REF_COUNTED_AND_CAN_MAKE_WEAK_PTR_IMPL;

    static RemoteAudioOutputReconnector& singleton()
    {
        static NeverDestroyed<Ref<RemoteAudioOutputReconnector>> reconnector = adoptRef(*new RemoteAudioOutputReconnector);
        return reconnector.get();
    }

    // The connection new streams open on, starting a GPU process if there is none.
    Ref<IPC::Connection> ensureConnection()
    {
        ASSERT(isMainThread());
        Ref gpuProcessConnection = WebProcess::singleton().ensureGPUProcessConnection();
        Ref connection = gpuProcessConnection->connection();
        Locker locker { connectionLock };
        if (currentConnection() != connection.ptr()) {
            currentConnection() = connection.copyRef();
            gpuProcessConnection->addClient(*this);
        }
        return connection;
    }

    void reopenStreams()
    {
        ASSERT(isMainThread());
        Vector<Ref<RemoteAudioOutputStreamProxy>> streams;
        for (auto& stream : liveStreams().values()) {
            Ref proxy = static_cast<RemoteAudioOutputStreamProxy&>(stream.get());
            if (!proxy->isClosed())
                streams.append(WTF::move(proxy));
        }
        if (streams.isEmpty())
            return;
        Ref connection = ensureConnection();
        for (auto& stream : streams)
            stream->openOn(connection);
        RELEASE_LOG(Media, "RemoteAudioOutputChannelProxy: %zu stream(s) open in the GPU process again", streams.size());
    }

private:
    RemoteAudioOutputReconnector() = default;

    void gpuProcessConnectionDidClose(GPUProcessConnection& gpuProcessConnection) final
    {
        {
            Locker locker { connectionLock };
            if (currentConnection() == &gpuProcessConnection.connection())
                currentConnection() = nullptr;
        }
        reopenStreamsSoon();
    }
};

// On the next main run loop turn, once WebProcess has let go of the closed connection, so that
// ensureGPUProcessConnection() starts a new GPU process instead of returning the old one.
static void reopenStreamsSoon()
{
    RunLoop::mainSingleton().dispatch([] {
        RemoteAudioOutputReconnector::singleton().reopenStreams();
    });
}

class RemoteAudioOutputChannelProxy final : public RemoteAudioOutputChannel {
public:
    static Ref<RemoteAudioOutputChannelProxy> create() { return adoptRef(*new RemoteAudioOutputChannelProxy); }

private:
    RemoteAudioOutputChannelProxy() = default;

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

        static std::atomic<uint64_t> lastStreamID { 0 };
        auto stream = RemoteAudioOutputStreamProxy::create(++lastStreamID, parameters, memory.releaseNonNull());
        liveStreams().add(stream.get());

        RefPtr<IPC::Connection> connection;
        {
            Locker locker { connectionLock };
            connection = currentConnection();
        }
        if (connection)
            stream->openOn(*connection);
        else {
            // The GPU process just ended: the stream opens with the others in the new one.
            reopenStreamsSoon();
        }
        return stream;
    }
};

void installRemoteAudioOutputIfEnabled()
{
    auto* enabled = getenv("GLASS_REMOTE_AUDIO");
    if (!enabled || strcmp(enabled, "1"))
        return;
    setRemoteAudioOutputChannelFactory([]() -> RefPtr<RemoteAudioOutputChannel> {
        // Main thread, when a sink is made: makes sure there is a GPU process for its stream to open in.
        RemoteAudioOutputReconnector::singleton().ensureConnection();
        return RemoteAudioOutputChannelProxy::create();
    });
}

} // namespace WebKit

#endif
