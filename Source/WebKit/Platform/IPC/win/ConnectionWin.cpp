/*
 * Copyright (C) 2017 Sony Interactive Entertainment Inc.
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
#include "Connection.h"

#include "Decoder.h"
#include "Encoder.h"
#include "IPCUtilities.h"
#include "Logging.h"
#include <wtf/ArgumentCoder.h>
#include <wtf/CryptographicallyRandomNumber.h>
#include <wtf/HexNumber.h>
#include <wtf/Scope.h>
#include <wtf/text/MakeString.h>
#include <sddl.h>

namespace IPC {

// Every frame on the pipe is a message, then one entry for each of its attachments (handles), then a footer naming
// the sender. Each side's first frame is a hello: no message, no attachments.
//
// Handing a handle over needs DuplicateHandle with a handle to the other process opened with PROCESS_DUP_HANDLE,
// which Windows refuses towards a more trusted (higher integrity) process. So a handle goes to a less trusted
// receiver (a web process at low integrity) by push: the sender puts it into the receiver and sends its value there.
// Otherwise the receiver pulls it out of the sender, which closes the sender's copy. Only a process below medium
// integrity accepts pushed handles: a less trusted sender can't make a more trusted receiver adopt a handle value.
enum class AttachmentTransfer : uint32_t { None, Pull, Push };

struct FrameAttachment {
    uint64_t value;
    AttachmentTransfer transfer;
    uint32_t reserved;
};
static_assert(sizeof(FrameAttachment) == 16);

struct FrameFooter {
    uint32_t attachmentCount;
    uint32_t senderProcessID;
    uint32_t reserved;
    uint32_t magic;
};
static_assert(sizeof(FrameFooter) == 16);

static constexpr uint32_t frameMagic = 0x47495043;

// Pseudo-handles (the current process, thread, token...) are small negative values; they never travel.
static bool isRealHandleValue(uint64_t value)
{
    auto valueAsInt = static_cast<int32_t>(value);
    return value && (valueAsInt >= 0 || valueAsInt < -12);
}

static std::optional<DWORD> integrityLevel(HANDLE process)
{
    HANDLE token = nullptr;
    if (!::OpenProcessToken(process, TOKEN_QUERY, &token))
        return std::nullopt;
    auto closeToken = makeScopeExit([&] {
        ::CloseHandle(token);
    });
    DWORD size = 0;
    ::GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &size);
    if (size < sizeof(TOKEN_MANDATORY_LABEL))
        return std::nullopt;
    Vector<uint8_t> buffer(size);
    if (!::GetTokenInformation(token, TokenIntegrityLevel, buffer.mutableSpan().data(), size, &size))
        return std::nullopt;
    PSID sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(buffer.mutableSpan().data())->Label.Sid;
    UCHAR count = *::GetSidSubAuthorityCount(sid);
    if (!count)
        return std::nullopt;
    return *::GetSidSubAuthority(sid, count - 1);
}

static std::optional<DWORD> ownIntegrityLevel()
{
    static std::optional<DWORD> level = integrityLevel(::GetCurrentProcess());
    return level;
}

static bool acceptsPushedHandles()
{
    auto level = ownIntegrityLevel();
    return level && *level < SECURITY_MANDATORY_MEDIUM_RID;
}

// FIXME: Rename this or use a different constant on windows.
static const size_t inlineMessageMaxSize = 4096;

// Glass (web process sandbox S4): a process with a restricted token (GLASS_RESTRICTED_TOKEN) passes every access check
// twice, the second time with only its restricting SIDs (Everyone, Users, RESTRICTED, its logon session). A named pipe
// made without a security descriptor gets the pipe default (full control for SYSTEM, administrators and the owner;
// read for Everyone), so such a process could make its own pipe but not open its client end, and every connection it
// sets up (the GPU process one first) failed. Its pipes get the owner and its logon session instead, which pass both
// checks; nobody else ever opens these pipes by name (the client end travels as a handle). Other processes keep the
// default.
static SECURITY_ATTRIBUTES* pipeSecurityAttributes()
{
    static SECURITY_ATTRIBUTES* attributes = [] () -> SECURITY_ATTRIBUTES* {
        HANDLE token = nullptr;
        if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token))
            return nullptr;
        auto closeToken = makeScopeExit([&] {
            ::CloseHandle(token);
        });
        if (!::IsTokenRestricted(token))
            return nullptr;
        DWORD size = 0;
        ::GetTokenInformation(token, TokenLogonSid, nullptr, 0, &size);
        if (size < sizeof(TOKEN_GROUPS))
            return nullptr;
        Vector<uint8_t> buffer(size);
        if (!::GetTokenInformation(token, TokenLogonSid, buffer.mutableSpan().data(), size, &size))
            return nullptr;
        auto* groups = reinterpret_cast<TOKEN_GROUPS*>(buffer.mutableSpan().data());
        LPSTR logonSid = nullptr;
        if (!groups->GroupCount || !::ConvertSidToStringSidA(groups->Groups[0].Sid, &logonSid))
            return nullptr;
        auto descriptor = makeString("D:(A;;GA;;;OW)(A;;GA;;;SY)(A;;GA;;;"_s, String::fromLatin1(logonSid), ')');
        ::LocalFree(logonSid);
        PSECURITY_DESCRIPTOR securityDescriptor = nullptr;
        if (!::ConvertStringSecurityDescriptorToSecurityDescriptorW(descriptor.wideCharacters().span().data(), SDDL_REVISION_1, &securityDescriptor, nullptr))
            return nullptr;
        // Kept for the life of the process.
        return new SECURITY_ATTRIBUTES { sizeof(SECURITY_ATTRIBUTES), securityDescriptor, FALSE };
    }();
    return attributes;
}

bool createServerAndClientIdentifiers(HANDLE& serverIdentifier, HANDLE& clientIdentifier)
{
    String pipeName;

    // Both calls return INVALID_HANDLE_VALUE, not null, when they fail.
    do {
        pipeName = makeString("\\\\.\\pipe\\com.apple.WebKit."_s, hex(cryptographicallyRandomNumber<unsigned>()));

        serverIdentifier = ::CreateNamedPipe(pipeName.wideCharacters().span().data(),
            PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE, 1, inlineMessageMaxSize, inlineMessageMaxSize,
            0, pipeSecurityAttributes());
    } while (serverIdentifier == INVALID_HANDLE_VALUE && ::GetLastError() == ERROR_PIPE_BUSY);

    if (!serverIdentifier || serverIdentifier == INVALID_HANDLE_VALUE)
        return false;

    clientIdentifier = ::CreateFileW(pipeName.wideCharacters().span().data(), GENERIC_READ | GENERIC_WRITE, 0, 0, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, 0);
    if (!clientIdentifier || clientIdentifier == INVALID_HANDLE_VALUE) {
        WTFLogAlways("Glass: couldn't open the client end of an IPC pipe (%lu)", ::GetLastError());
        ::CloseHandle(serverIdentifier);
        return false;
    }

    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!::SetNamedPipeHandleState(clientIdentifier, &mode, 0, 0)) {
        ::CloseHandle(serverIdentifier);
        ::CloseHandle(clientIdentifier);
        return false;
    }

    return true;
}

void Connection::platformInitialize(Identifier&& identifier)
{
    m_connectionPipe = identifier.handle;
}

void Connection::platformInvalidate()
{
    if (m_connectionPipe == INVALID_HANDLE_VALUE)
        return;

    m_isConnected = false;

    m_readListener.close();
    m_writeListener.close();

    ::CloseHandle(m_connectionPipe);
    m_connectionPipe = INVALID_HANDLE_VALUE;
    m_remoteProcess = { };
}

void Connection::readEventHandler()
{
    if (m_connectionPipe == INVALID_HANDLE_VALUE)
        return;

    while (true) {
        // Check if we got some data.
        DWORD numberOfBytesRead = 0;
        if (!::GetOverlappedResult(m_connectionPipe, &m_readListener.state(), &numberOfBytesRead, FALSE)) {
            DWORD error = ::GetLastError();
            switch (error) {
            case ERROR_BROKEN_PIPE:
                close();
                return;
            case ERROR_MORE_DATA: {
                // Read the rest of the message out of the pipe.

                DWORD bytesToRead = 0;
                if (!::PeekNamedPipe(m_connectionPipe, 0, 0, 0, 0, &bytesToRead)) {
                    DWORD error = ::GetLastError();
                    if (error == ERROR_BROKEN_PIPE) {
                        close();
                        return;
                    }
                    ASSERT_NOT_REACHED();
                    return;
                }

                // ::GetOverlappedResult told us there's more data. ::PeekNamedPipe shouldn't
                // contradict it!
                ASSERT(bytesToRead);
                if (!bytesToRead)
                    break;

                m_readBuffer.grow(m_readBuffer.size() + bytesToRead);
                if (!::ReadFile(m_connectionPipe, m_readBuffer.mutableSpan().subspan(numberOfBytesRead).data(), bytesToRead, 0, &m_readListener.state())) {
                    ASSERT_NOT_REACHED();
                    return;
                }
                continue;
            }

            // FIXME: We should figure out why we're getting this error.
            case ERROR_IO_INCOMPLETE:
                return;
            default:
                ASSERT_NOT_REACHED();
            }
        }

        if (!m_readBuffer.isEmpty()) {
            // We have a frame, let's dispatch its message.
            didReceiveFrame(m_readBuffer.span());
            if (m_connectionPipe == INVALID_HANDLE_VALUE)
                return;
        }

        // Find out the size of the next message in the pipe (if there is one) so that we can read
        // it all in one operation. (This is just an optimization to avoid an extra pass through the
        // loop (if we chose a buffer size that was too small) or allocating extra memory (if we
        // chose a buffer size that was too large).)
        DWORD bytesToRead = 0;
        if (!::PeekNamedPipe(m_connectionPipe, 0, 0, 0, 0, &bytesToRead)) {
            DWORD error = ::GetLastError();
            if (error == ERROR_BROKEN_PIPE) {
                close();
                return;
            }
            ASSERT_NOT_REACHED();
        }
        if (!bytesToRead) {
            // There's no message waiting in the pipe. Schedule a read of the first byte of the
            // next message. We'll find out the message's actual size when it arrives. (If we
            // change this to read more than a single byte for performance reasons, we'll have to
            // deal with m_readBuffer potentially being larger than the message we read after
            // calling ::GetOverlappedResult above.)
            bytesToRead = 1;
        }

        m_readBuffer.resize(bytesToRead);

        // Either read the next available message (which should occur synchronously), or start an
        // asynchronous read of the next message that becomes available.
        BOOL result = ::ReadFile(m_connectionPipe, m_readBuffer.mutableSpan().data(), m_readBuffer.size(), 0, &m_readListener.state());
        if (result) {
            // There was already a message waiting in the pipe, and we read it synchronously.
            // Process it.
            continue;
        }

        DWORD error = ::GetLastError();

        if (error == ERROR_IO_PENDING) {
            // There are no messages in the pipe currently. readEventHandler will be called again once there is a message.
            return;
        }

        if (error == ERROR_MORE_DATA) {
            // Either a message is available when we didn't think one was, or the message is larger
            // than ::PeekNamedPipe told us. The former seems far more likely. Probably the message
            // became available between our calls to ::PeekNamedPipe and ::ReadFile above. Go back
            // to the top of the loop to use ::GetOverlappedResult to retrieve the available data.
            continue;
        }

        if (error == ERROR_BROKEN_PIPE) {
            close();
            return;
        }

        // FIXME: We need to handle other errors here.
        ASSERT_NOT_REACHED();
    }
}

void Connection::writeEventHandler()
{
    if (m_connectionPipe == INVALID_HANDLE_VALUE)
        return;

    DWORD numberOfBytesWritten = 0;
    if (!::GetOverlappedResult(m_connectionPipe, &m_writeListener.state(), &numberOfBytesWritten, FALSE)) {
        DWORD error = ::GetLastError();

        if (error == ERROR_IO_INCOMPLETE) {
            // FIXME: We should figure out why we're getting this error.
            return;
        }
        if (error == ERROR_BROKEN_PIPE) {
            close();
            return;
        }
        ASSERT_NOT_REACHED();
    }

    // The pending write has finished, so we are now done with its frame. Clearing this will allow us to send messages again.
    m_pendingWriteFrame = { };
    m_writeInFlight = false;

    // Now that the pending write has finished, we can try to send a new message.
    sendOutgoingMessages();
}

void Connection::invokeReadEventHandler()
{
    m_connectionQueue->dispatch([this, protectedThis = Ref { *this }] {
        readEventHandler();
    });
}

void Connection::invokeWriteEventHandler()
{
    m_connectionQueue->dispatch([this, protectedThis = Ref { *this }] {
        writeEventHandler();
    });
}

void Connection::platformOpen()
{
    // We connected the two ends of the pipe in createServerAndClientIdentifiers.
    m_isConnected = true;

    // Start listening for read and write state events.
    m_readListener.open([this] {
        invokeReadEventHandler();
    });

    m_writeListener.open([this] {
        invokeWriteEventHandler();
    });

    // Say who we are first; messages wait for the other side's hello (see platformCanSendOutgoingMessages).
    m_connectionQueue->dispatch([this, protectedThis = Ref { *this }] {
        sendHello();
    });

    // Schedule a read.
    invokeReadEventHandler();
}

auto Connection::platformCreateOutgoingMessages(UniqueRef<Encoder>&& encoder) -> Vector<OutgoingMessage, 1>
{
    Vector<OutgoingMessage, 1> messages;
    messages.append(WTF::move(encoder));
    return messages;
}

bool Connection::platformCanSendOutgoingMessages() const
{
    return m_isConnected && m_remoteProcessID && !platformHasMessageInFlight();
}

auto Connection::platformSendOutgoingMessage(OutgoingMessage& message) -> PlatformSendResult
{
    sendOutgoingMessage(WTF::move(message));
    return PlatformSendResult::Done;
}

bool Connection::platformHasMessageInFlight() const
{
    // We only allow sending one asynchronous message at a time. If we wanted to send more than one
    // at once, we'd have to use multiple OVERLAPPED structures and hold onto multiple pending
    // MessageEncoders (one of each for each simultaneous asynchronous message).
    return m_writeInFlight;
}

bool Connection::sendOutgoingMessage(UniqueRef<Encoder>&& encoder)
{
    ASSERT(!m_writeInFlight);
    ASSERT(m_remoteProcessID);

    // Just bail if the handle has been closed.
    if (m_connectionPipe == INVALID_HANDLE_VALUE)
        return false;

    // We put the message ID last.
    encoder.get() << 0;

    auto message = encoder->span();
    auto attachments = encoder->releaseAttachments();
    Vector<uint8_t> frame;
    frame.reserveInitialCapacity(message.size() + attachments.size() * sizeof(FrameAttachment) + sizeof(FrameFooter));
    frame.append(message);

    for (auto& attachment : attachments) {
        FrameAttachment entry { };
        HANDLE handle = attachment.leak();
        auto value = reinterpret_cast<uintptr_t>(handle);
        if (handle == INVALID_HANDLE_VALUE || !isRealHandleValue(value)) {
            // Empty. A pseudo-handle never travels: pushed, it would give the receiver a handle to this process.
            ASSERT(handle == INVALID_HANDLE_VALUE || !handle);
            entry.transfer = AttachmentTransfer::None;
        } else if (m_pushesHandles) {
            HANDLE remoteHandle = nullptr;
            // DUPLICATE_CLOSE_SOURCE closes this process's copy even if the duplication fails.
            if (::DuplicateHandle(::GetCurrentProcess(), handle, m_remoteProcess.get(), &remoteHandle, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE)) {
                entry.transfer = AttachmentTransfer::Push;
                entry.value = reinterpret_cast<uintptr_t>(remoteHandle);
            } else {
                RELEASE_LOG_ERROR(IPC, "Connection: couldn't hand a handle over to process %lu (%lu)", *m_remoteProcessID, ::GetLastError());
                entry.transfer = AttachmentTransfer::None;
            }
        } else {
            // The receiver takes it out of this process and closes this copy.
            entry.transfer = AttachmentTransfer::Pull;
            entry.value = value;
        }
        frame.append(asByteSpan(entry));
    }

    FrameFooter footer { static_cast<uint32_t>(attachments.size()), ::GetCurrentProcessId(), 0, frameMagic };
    frame.append(asByteSpan(footer));
    return writeFrame(WTF::move(frame));
}

void Connection::sendHello()
{
    if (m_connectionPipe == INVALID_HANDLE_VALUE)
        return;
    ASSERT(!m_writeInFlight);
    FrameFooter footer { 0, ::GetCurrentProcessId(), 0, frameMagic };
    Vector<uint8_t> frame;
    frame.append(asByteSpan(footer));
    writeFrame(WTF::move(frame));
}

bool Connection::writeFrame(Vector<uint8_t>&& frame)
{
    // Held until the write completes (writeEventHandler).
    m_pendingWriteFrame = WTF::move(frame);
    if (::WriteFile(m_connectionPipe, m_pendingWriteFrame.span().data(), m_pendingWriteFrame.size(), 0, &m_writeListener.state())) {
        // We successfully sent this frame.
        return true;
    }

    DWORD error = ::GetLastError();

    if (error == ERROR_NO_DATA) {
        // The pipe is being closed.
        close();
        return false;
    }

    if (error != ERROR_IO_PENDING) {
        ASSERT_NOT_REACHED();
        return false;
    }

    // We can only send one asynchronous frame at a time (see comment in platformHasMessageInFlight).
    m_writeInFlight = true;
    return false;
}

void Connection::didReceiveFrame(std::span<const uint8_t> frame)
{
    auto invalidFrame = [&](ASCIILiteral reason) {
        RELEASE_LOG_ERROR(IPC, "Connection: invalid frame from process %lu: %" PUBLIC_LOG_STRING, m_remoteProcessID.value_or(0), reason.characters());
        connectionDidClose();
    };

    FrameFooter footer { };
    if (frame.size() < sizeof(footer))
        return invalidFrame("too short"_s);
    memcpySpan(asMutableByteSpan(footer), frame.last(sizeof(footer)));
    size_t room = frame.size() - sizeof(footer);
    if (footer.magic != frameMagic || footer.attachmentCount > room / sizeof(FrameAttachment))
        return invalidFrame("bad footer"_s);

    if (!m_remoteProcessID) {
        if (!setRemoteProcess(footer.senderProcessID))
            return invalidFrame("bad sender"_s);
        // Messages that waited for the hello can go now.
        sendOutgoingMessages();
        if (m_connectionPipe == INVALID_HANDLE_VALUE)
            return;
    } else if (footer.senderProcessID != *m_remoteProcessID)
        return invalidFrame("sender changed"_s);

    size_t entriesSize = footer.attachmentCount * sizeof(FrameAttachment);
    auto message = frame.first(room - entriesSize);
    if (message.empty()) {
        // A hello.
        if (footer.attachmentCount)
            return invalidFrame("hello with attachments"_s);
        return;
    }

    auto attachments = receiveAttachments(frame.subspan(message.size(), entriesSize));
    if (!attachments)
        return invalidFrame("bad attachment"_s);
    auto decoder = Decoder::create(message, WTF::move(*attachments));
    if (!decoder)
        return invalidFrame("bad message"_s);
    processIncomingMessage(makeUniqueRefFromNonNullUniquePtr(WTF::move(decoder)));
}

bool Connection::setRemoteProcess(DWORD processID)
{
    if (!processID)
        return false;
    m_remoteProcessID = processID;
    // Windows refuses PROCESS_DUP_HANDLE towards a more trusted process; then that side pushes handles to this one.
    if (HANDLE process = ::OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processID))
        m_remoteProcess = Win32Handle::adopt(process);
    if (m_remoteProcess) {
        auto ownLevel = ownIntegrityLevel();
        auto remoteLevel = integrityLevel(m_remoteProcess.get());
        m_pushesHandles = ownLevel && remoteLevel && *ownLevel > *remoteLevel;
    }
    return true;
}

std::optional<Vector<Attachment>> Connection::receiveAttachments(std::span<const uint8_t> entries)
{
    size_t count = entries.size() / sizeof(FrameAttachment);
    // Decoder takes attachments from the end, so the first one encoded goes last.
    Vector<Attachment> attachments(count);
    for (size_t i = 0; i < count; ++i) {
        FrameAttachment entry { };
        memcpySpan(asMutableByteSpan(entry), entries.subspan(i * sizeof(FrameAttachment), sizeof(FrameAttachment)));
        Win32Handle handle;
        switch (entry.transfer) {
        case AttachmentTransfer::None:
            break;
        case AttachmentTransfer::Pull: {
            // From the process at the other end only (it can't name another one).
            if (!m_remoteProcess || !isRealHandleValue(entry.value))
                break;
            HANDLE duplicate = nullptr;
            if (::DuplicateHandle(m_remoteProcess.get(), reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.value)), ::GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS | DUPLICATE_CLOSE_SOURCE))
                handle = Win32Handle::adopt(duplicate);
            break;
        }
        case AttachmentTransfer::Push:
            if (!acceptsPushedHandles())
                return std::nullopt;
            if (isRealHandleValue(entry.value))
                handle = Win32Handle::adopt(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(entry.value)));
            break;
        default:
            return std::nullopt;
        }
        attachments[count - i - 1] = WTF::move(handle);
    }
    return attachments;
}

void Connection::EventListener::open(Function<void()>&& handler)
{
    m_handler = WTF::move(handler);

    memset(&m_state, 0, sizeof(m_state));
    m_state.hEvent = ::CreateEventW(0, FALSE, FALSE, 0);

    BOOL result;
    result = ::RegisterWaitForSingleObject(&m_waitHandle, m_state.hEvent, callback, this, INFINITE, WT_EXECUTEDEFAULT);
    ASSERT_UNUSED(result, result);
}

void Connection::EventListener::callback(void* data, BOOLEAN timerOrWaitFired)
{
    ASSERT_ARG(data, data);
    ASSERT_ARG(timerOrWaitFired, !timerOrWaitFired);

    auto* listener = static_cast<Connection::EventListener*>(data);
    listener->m_handler();
}

void Connection::EventListener::close()
{
    // We call ::UnregisterWaitEx directly here. Since ::UnregisterWaitEx drains all the remaining tasks here,
    // it would cause deadlock if this function itself is executed in Windows callback functions. But this call
    // is safe since our callbacks immediately dispatch a task to WorkQueue. And no Windows callbacks call this
    // Connection::EventListener::close().
    // https://msdn.microsoft.com/en-us/library/windows/desktop/ms685061(v=vs.85).aspx
    //
    // And do not ::CloseHandle(m_waitHandle).
    // > Note that a wait handle cannot be used in functions that require an object handle, such as CloseHandle.
    // https://msdn.microsoft.com/en-us/library/windows/desktop/ms685061(v=vs.85).aspx
    ::UnregisterWaitEx(m_waitHandle, INVALID_HANDLE_VALUE);
    m_waitHandle = INVALID_HANDLE_VALUE;

    ::CloseHandle(m_state.hEvent);
    m_state.hEvent = 0;

    m_handler = Function<void()>();
}

std::optional<Connection::ConnectionIdentifierPair> Connection::createConnectionIdentifierPair()
{
    HANDLE serverIdentifier;
    HANDLE clientIdentifier;
    if (!createServerAndClientIdentifiers(serverIdentifier, clientIdentifier)) {
        LOG_ERROR("Failed to create server and client identifiers");
        return std::nullopt;
    }
    return ConnectionIdentifierPair { Identifier { Win32Handle::adopt(serverIdentifier) }, Win32Handle::adopt(clientIdentifier) };
}

} // namespace IPC
