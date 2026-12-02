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
#include "NetworkMDNSRegister.h"

#if ENABLE(WEB_RTC) && OS(WINDOWS)

#include "Logging.h"
#include "NetworkConnectionToWebProcess.h"
#include <WebCore/MDNSRegisterError.h>
#include <wtf/Lock.h>
#include <wtf/MainThread.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/Threading.h>
#include <wtf/ThreadSafeRefCounted.h>
#include <wtf/UUID.h>
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>
#include <wtf/text/StringHash.h>

#include <winsock2.h>
#include <mswsock.h>
#include <ws2tcpip.h>

// Glass: unless the page is capturing, WebRTC hides host candidates behind random "<uuid>.local" names, which only
// work if something answers for them. Windows has no Avahi, and its own responder (DnsServiceRegister) answers for a
// registered service but not A queries for the service's host name, which is all ICE asks. So, as Chromium does on
// Windows, the network process answers for its names itself: a UDP socket on 5353 shared with Windows' responder
// (SO_REUSEADDR), joined to 224.0.0.251 on each registered address's interface, open only while some document has
// a name. IPv4 only, like the Cocoa path; IPv6 names resolve inside this browser only.
//
// Names are also remembered per connection (m_registeredNames) and for the whole network process, and
// NetworkRTCProvider::createResolver() asks registeredAddress() before DNS, so peers in the same browser never depend
// on multicast. Other names (another browser, another PC) go to getaddrinfo() in DNSResolveQueueCurl, which Windows
// answers with its mDNS resolver for ".local".

namespace WebKit {

#define MDNS_RELEASE_LOG(fmt, ...) RELEASE_LOG(Network, "%p - NetworkMDNSRegister::" fmt, this, ##__VA_ARGS__)

namespace {

constexpr uint16_t mdnsPort = 5353;
constexpr uint16_t typeA = 1;
constexpr uint16_t typeANY = 255;
constexpr uint16_t classIN = 1;
constexpr uint16_t cacheFlush = 0x8000;
constexpr uint32_t multicastTTL = 120;
constexpr uint32_t legacyUnicastTTL = 10; // RFC 6762 section 6.7.

static in_addr mdnsGroup()
{
    in_addr group { };
    group.s_addr = htonl(0xE00000FB); // 224.0.0.251
    return group;
}

// Reads a possibly compressed name; false if the packet is malformed.
static bool readName(std::span<const uint8_t> packet, size_t& offset, StringBuilder& name, unsigned depth = 0)
{
    if (depth > 8)
        return false;
    while (offset < packet.size()) {
        uint8_t length = packet[offset];
        if (!length) {
            ++offset;
            return true;
        }
        if ((length & 0xC0) == 0xC0) {
            if (offset + 1 >= packet.size())
                return false;
            size_t pointer = ((length & 0x3F) << 8) | packet[offset + 1];
            offset += 2;
            return readName(packet, pointer, name, depth + 1);
        }
        if (length & 0xC0 || offset + 1 + length > packet.size())
            return false;
        if (!name.isEmpty())
            name.append('.');
        name.append(packet.subspan(offset + 1, length));
        offset += 1 + length;
    }
    return false;
}

// Names here are "<uuid>.local": ASCII, labels well under 64 characters.
static void appendName(Vector<uint8_t>& out, StringView name)
{
    for (auto label : name.split('.')) {
        out.append(static_cast<uint8_t>(label.length()));
        for (unsigned i = 0; i < label.length(); ++i)
            out.append(static_cast<uint8_t>(label[i]));
    }
    out.append(0);
}

static void append16(Vector<uint8_t>& out, uint16_t value)
{
    out.append(static_cast<uint8_t>(value >> 8));
    out.append(static_cast<uint8_t>(value));
}

static void append32(Vector<uint8_t>& out, uint32_t value)
{
    append16(out, static_cast<uint16_t>(value >> 16));
    append16(out, static_cast<uint16_t>(value));
}

// The names this network process answers for. Main run loop adds and removes; the responder thread looks up.
class MDNSResponder {
public:
    static MDNSResponder& singleton()
    {
        static NeverDestroyed<MDNSResponder> responder;
        return responder.get();
    }

    bool add(const String& name, in_addr address)
    {
        ASSERT(isMainRunLoop());
        {
            Locker locker { m_lock };
            m_names.set(name.isolatedCopy(), address);
        }
        if (!m_socket && !start())
            return false;
        join(address);
        return true;
    }

    void remove(const String& name)
    {
        ASSERT(isMainRunLoop());
        bool empty;
        {
            Locker locker { m_lock };
            m_names.remove(name);
            empty = m_names.isEmpty();
        }
        if (empty && m_socket) {
            // The thread closes the socket within a receive timeout; a later start() opens a new one.
            m_socket->stopped = true;
            m_socket = nullptr;
        }
    }

private:
    struct Socket : ThreadSafeRefCounted<Socket> {
        explicit Socket(SOCKET handle) : handle(handle) { }
        ~Socket() { closesocket(handle); }
        const SOCKET handle;
        std::atomic<bool> stopped { false };
    };

    bool start()
    {
        SOCKET handle = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (handle == INVALID_SOCKET)
            return false;
        auto socket = adoptRef(*new Socket(handle));
        BOOL yes = TRUE;
        setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in local { };
        local.sin_family = AF_INET;
        local.sin_port = htons(mdnsPort);
        if (bind(handle, reinterpret_cast<const sockaddr*>(&local), sizeof(local))) {
            RELEASE_LOG_ERROR(Network, "MDNSResponder: bind to port 5353 failed (%d)", WSAGetLastError());
            return false;
        }
        DWORD timeout = 250;
        setsockopt(handle, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
        BYTE ttl = 255;
        setsockopt(handle, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
        // Otherwise an ICMP "port unreachable" for a unicast answer fails the next recvfrom() with WSAECONNRESET.
        BOOL reportReset = FALSE;
        DWORD bytesReturned = 0;
        WSAIoctl(handle, SIO_UDP_CONNRESET, &reportReset, sizeof(reportReset), nullptr, 0, &bytesReturned, nullptr, nullptr);

        m_socket = socket.copyRef();
        Thread::create("MDNSResponder"_s, [this, socket = WTF::move(socket)] {
            run(socket.get());
        })->detach();

        Vector<in_addr> addresses;
        {
            Locker locker { m_lock };
            addresses = copyToVector(m_names.values());
        }
        for (auto& address : addresses)
            join(address);
        return true;
    }

    void join(in_addr address)
    {
        ip_mreq membership { };
        membership.imr_multiaddr = mdnsGroup();
        membership.imr_interface = address;
        // Joining an interface twice fails with WSAEADDRINUSE, which is fine.
        setsockopt(m_socket->handle, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&membership), sizeof(membership));
    }

    std::optional<in_addr> addressFor(const String& name)
    {
        Locker locker { m_lock };
        auto iterator = m_names.find(name);
        if (iterator == m_names.end())
            return std::nullopt;
        return iterator->value;
    }

    void run(Socket& socket)
    {
        std::array<uint8_t, 1500> buffer;
        while (!socket.stopped) {
            sockaddr_in from { };
            int fromLength = sizeof(from);
            int received = recvfrom(socket.handle, reinterpret_cast<char*>(buffer.data()), buffer.size(), 0, reinterpret_cast<sockaddr*>(&from), &fromLength);
            if (received == SOCKET_ERROR) {
                int error = WSAGetLastError();
                if (error == WSAETIMEDOUT || error == WSAEMSGSIZE)
                    continue;
                RELEASE_LOG_ERROR(Network, "MDNSResponder: recvfrom failed (%d), no longer answering", error);
                return;
            }
            if (received >= 12)
                answer(socket, std::span<const uint8_t> { buffer }.first(received), from);
        }
    }

    void answer(Socket& socket, std::span<const uint8_t> query, const sockaddr_in& from)
    {
        if (query[2] & 0x80)
            return; // A response, not a query.
        unsigned questions = (query[4] << 8) | query[5];
        bool legacyUnicast = ntohs(from.sin_port) != mdnsPort;
        size_t offset = 12;
        for (unsigned i = 0; i < questions; ++i) {
            StringBuilder nameBuilder;
            if (!readName(query, offset, nameBuilder) || offset + 4 > query.size())
                return;
            uint16_t type = (query[offset] << 8) | query[offset + 1];
            bool wantsUnicast = query[offset + 2] & 0x80;
            offset += 4;
            if (type != typeA && type != typeANY)
                continue;
            auto name = nameBuilder.toString();
            auto address = addressFor(name);
            if (!address)
                continue;

            Vector<uint8_t> response;
            // Header: a legacy resolver (not on port 5353) gets its ID and question back.
            append16(response, legacyUnicast ? ((query[0] << 8) | query[1]) : 0);
            append16(response, 0x8400); // Response, authoritative.
            append16(response, legacyUnicast ? 1 : 0);
            append16(response, 1);
            append16(response, 0);
            append16(response, 0);
            if (legacyUnicast) {
                appendName(response, name);
                append16(response, typeA);
                append16(response, classIN);
            }
            appendName(response, name);
            append16(response, typeA);
            append16(response, legacyUnicast ? classIN : classIN | cacheFlush);
            append32(response, legacyUnicast ? legacyUnicastTTL : multicastTTL);
            append16(response, 4);
            response.append(std::span { reinterpret_cast<const uint8_t*>(&address->s_addr), 4 });

            sockaddr_in to = from;
            if (!legacyUnicast && !wantsUnicast) {
                to = { };
                to.sin_family = AF_INET;
                to.sin_port = htons(mdnsPort);
                to.sin_addr = mdnsGroup();
                // Out of the interface the name's address belongs to.
                setsockopt(socket.handle, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&*address), sizeof(*address));
            }
            sendto(socket.handle, reinterpret_cast<const char*>(response.span().data()), response.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof(to));
        }
    }

    Lock m_lock;
    HashMap<String, in_addr, ASCIICaseInsensitiveHash> m_names WTF_GUARDED_BY_LOCK(m_lock);
    RefPtr<Socket> m_socket; // Main run loop only.
};

} // namespace

// Every name a document in this network process registered, so a peer in another web process of the same browser
// resolves it from memory.
static HashMap<String, String>& processRegisteredNames()
{
    ASSERT(isMainRunLoop());
    static NeverDestroyed<HashMap<String, String>> names;
    return names.get();
}

NetworkMDNSRegister::NetworkMDNSRegister(NetworkConnectionToWebProcess& connection)
    : m_connection(connection)
{
}

NetworkMDNSRegister::~NetworkMDNSRegister()
{
    for (auto& name : m_registeredNames.keys()) {
        processRegisteredNames().remove(name);
        MDNSResponder::singleton().remove(name);
    }
}

String NetworkMDNSRegister::registeredAddress(const String& name) const
{
    if (auto address = m_registeredNames.get(name); !address.isNull())
        return address;
    return processRegisteredNames().get(name);
}

void NetworkMDNSRegister::unregisterMDNSNames(WebCore::ScriptExecutionContextIdentifier documentIdentifier)
{
    for (auto& name : m_perDocumentRegisteredNames.take(documentIdentifier)) {
        m_registeredNames.remove(name);
        processRegisteredNames().remove(name);
        MDNSResponder::singleton().remove(name);
    }
}

void NetworkMDNSRegister::registerMDNSName(WebCore::ScriptExecutionContextIdentifier documentIdentifier, const String& ipAddress, CompletionHandler<void(const String&, std::optional<WebCore::MDNSRegisterError>)>&& completionHandler)
{
    auto name = makeString(WTF::UUID::createVersion4(), ".local"_s);

    if (ipAddress == "0.0.0.0"_s || ipAddress == "::"_s) {
        completionHandler(name, WebCore::MDNSRegisterError::BadParameter);
        return;
    }

    // From here on the name resolves inside this browser, whatever happens on the network.
    m_registeredNames.add(name, ipAddress);
    processRegisteredNames().add(name, ipAddress);
    m_perDocumentRegisteredNames.ensure(documentIdentifier, [] {
        return Vector<String>();
    }).iterator->value.append(name);

    in_addr ipv4 { };
    if (inet_pton(AF_INET, ipAddress.utf8().legacyCStringPointer(), &ipv4) != 1) {
        // FIXME: Answer AAAA queries too.
        completionHandler(name, WebCore::MDNSRegisterError::BadParameter);
        return;
    }

    if (!MDNSResponder::singleton().add(name, ipv4)) {
        MDNS_RELEASE_LOG("registerMDNSName could not open the mDNS responder");
        completionHandler(name, WebCore::MDNSRegisterError::DNSSD);
        return;
    }
    completionHandler(name, { });
}

} // namespace WebKit

#undef MDNS_RELEASE_LOG

#endif // ENABLE(WEB_RTC) && OS(WINDOWS)
