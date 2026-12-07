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
 * THIS SOFTWARE IS PROVIDED BY THE AUTHORS ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO
 * EVENT SHALL THE AUTHORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

// Glass: Web Authentication (passkeys, security keys, phones) on Windows, through Windows' WebAuthn API
// (webauthn.dll, Windows 10 1903 and later), the way Chrome, Edge and Firefox do it on Windows. Windows shows its
// own dialogs (Windows Hello, a phone's QR code, a security key's PIN) and does the CTAP work; the browser builds
// the client data, checks the caller, and turns the result into the page's response.

#include "config.h"
#include "WebAuthenticatorCoordinatorProxy.h"

#if ENABLE(WEB_AUTHN) && PLATFORM(WIN)

#include "Logging.h"
#include "RelatedOriginsValidator.h"
#include "WebAuthenticationRequestData.h"
#include "WebPageProxy.h"
#include "WebsiteDataStore.h"
#include <WebCore/AuthenticatorResponseData.h>
#include <WebCore/ExceptionData.h>
#include <WebCore/SecurityOrigin.h>
#include <WebCore/SecurityOriginData.h>
#include <WebCore/WebAuthenticationUtils.h>
#include <windows.h>
#include <webauthn.h>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <wtf/MainThread.h>
#include <wtf/Threading.h>
#include <wtf/text/Base64.h>

namespace WebKit {
using namespace WebCore;

namespace {

// webauthn.dll, loaded on first use (it isn't on Windows before 1903, and most pages never need it).
struct WindowsWebAuthn {
    decltype(&::WebAuthNGetApiVersionNumber) getApiVersionNumber { nullptr };
    decltype(&::WebAuthNIsUserVerifyingPlatformAuthenticatorAvailable) isUserVerifyingPlatformAuthenticatorAvailable { nullptr };
    decltype(&::WebAuthNAuthenticatorMakeCredential) makeCredential { nullptr };
    decltype(&::WebAuthNAuthenticatorGetAssertion) getAssertion { nullptr };
    decltype(&::WebAuthNFreeCredentialAttestation) freeCredentialAttestation { nullptr };
    decltype(&::WebAuthNFreeAssertion) freeAssertion { nullptr };
    decltype(&::WebAuthNGetCancellationId) getCancellationId { nullptr };
    decltype(&::WebAuthNCancelCurrentOperation) cancelCurrentOperation { nullptr };
    decltype(&::WebAuthNGetErrorName) getErrorName { nullptr };
    decltype(&::WebAuthNDeletePlatformCredential) deletePlatformCredential { nullptr }; // API 4 and later
    DWORD apiVersion { 0 };

    bool isAvailable() const { return makeCredential && getAssertion && freeCredentialAttestation && freeAssertion; }
};

const WindowsWebAuthn& windowsWebAuthn()
{
    static const WindowsWebAuthn api = [] {
        WindowsWebAuthn api;
        HMODULE module = LoadLibraryExW(L"webauthn.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module)
            return api;
        auto load = [module]<typename T>(T& function, const char* name) {
            function = reinterpret_cast<T>(GetProcAddress(module, name));
        };
        load(api.getApiVersionNumber, "WebAuthNGetApiVersionNumber");
        load(api.isUserVerifyingPlatformAuthenticatorAvailable, "WebAuthNIsUserVerifyingPlatformAuthenticatorAvailable");
        load(api.makeCredential, "WebAuthNAuthenticatorMakeCredential");
        load(api.getAssertion, "WebAuthNAuthenticatorGetAssertion");
        load(api.freeCredentialAttestation, "WebAuthNFreeCredentialAttestation");
        load(api.freeAssertion, "WebAuthNFreeAssertion");
        load(api.getCancellationId, "WebAuthNGetCancellationId");
        load(api.cancelCurrentOperation, "WebAuthNCancelCurrentOperation");
        load(api.getErrorName, "WebAuthNGetErrorName");
        load(api.deletePlatformCredential, "WebAuthNDeletePlatformCredential");
        api.apiVersion = api.getApiVersionNumber ? api.getApiVersionNumber() : WEBAUTHN_API_VERSION_1;
        return api;
    }();
    return api;
}

// GLASS_WEBAUTHN_LOG=<file>: a line per step (request, Windows' result, cancellation), for diagnosing on test PCs.
// Only what the request is (create/get, relying party, API version, results); never credentials or user names.
void diagnostic(const char* format, ...)
{
    static const std::optional<std::string> path = []() -> std::optional<std::string> {
        char buffer[MAX_PATH];
        DWORD length = GetEnvironmentVariableA("GLASS_WEBAUTHN_LOG", buffer, MAX_PATH);
        if (!length || length >= MAX_PATH)
            return std::nullopt;
        return std::string(buffer, length);
    }();
    if (!path)
        return;
    char line[512];
    va_list arguments;
    va_start(arguments, format);
    int written = vsnprintf(line, sizeof(line), format, arguments);
    va_end(arguments);
    if (written <= 0)
        return;
    SYSTEMTIME time;
    GetLocalTime(&time);
    if (FILE* file = fopen(path->c_str(), "a")) {
        fprintf(file, "%02u:%02u:%02u.%03u [%lu] %s\n", time.wHour, time.wMinute, time.wSecond, time.wMilliseconds, GetCurrentThreadId(), line);
        fclose(file);
    }
}

std::wstring toWide(const String& string)
{
    auto characters = string.wideCharacters();
    return std::wstring(characters.begin(), characters.end());
}

Vector<uint8_t> toBytes(std::span<const uint8_t> span)
{
    return Vector<uint8_t>(span);
}

Vector<uint8_t> toBytes(const BYTE* data, DWORD size)
{
    if (!data || !size)
        return { };
    return Vector<uint8_t>(std::span<const uint8_t> { data, size });
}

RefPtr<ArrayBuffer> toArrayBuffer(const Vector<uint8_t>& bytes)
{
    return ArrayBuffer::create(bytes.span());
}

DWORD transportBits(const Vector<AuthenticatorTransport>& transports, DWORD apiVersion)
{
    DWORD bits = 0;
    for (auto transport : transports) {
        switch (transport) {
        case AuthenticatorTransport::Usb: bits |= WEBAUTHN_CTAP_TRANSPORT_USB; break;
        case AuthenticatorTransport::Nfc: bits |= WEBAUTHN_CTAP_TRANSPORT_NFC; break;
        case AuthenticatorTransport::Ble: bits |= WEBAUTHN_CTAP_TRANSPORT_BLE; break;
        case AuthenticatorTransport::Internal: bits |= WEBAUTHN_CTAP_TRANSPORT_INTERNAL; break;
        // Older Windows rejects transport bits it doesn't know, which would turn a hint into a failure.
        case AuthenticatorTransport::Cable:
        case AuthenticatorTransport::Hybrid: if (apiVersion >= WEBAUTHN_API_VERSION_6) bits |= WEBAUTHN_CTAP_TRANSPORT_HYBRID; break;
        case AuthenticatorTransport::SmartCard: if (apiVersion >= WEBAUTHN_API_VERSION_6) bits |= WEBAUTHN_CTAP_TRANSPORT_SMART_CARD; break;
        }
    }
    return bits;
}

Vector<AuthenticatorTransport> transportsFromBits(DWORD bits)
{
    Vector<AuthenticatorTransport> transports;
    if (bits & WEBAUTHN_CTAP_TRANSPORT_USB) transports.append(AuthenticatorTransport::Usb);
    if (bits & WEBAUTHN_CTAP_TRANSPORT_NFC) transports.append(AuthenticatorTransport::Nfc);
    if (bits & WEBAUTHN_CTAP_TRANSPORT_BLE) transports.append(AuthenticatorTransport::Ble);
    if (bits & WEBAUTHN_CTAP_TRANSPORT_INTERNAL) transports.append(AuthenticatorTransport::Internal);
    if (bits & WEBAUTHN_CTAP_TRANSPORT_HYBRID) transports.append(AuthenticatorTransport::Hybrid);
    if (bits & WEBAUTHN_CTAP_TRANSPORT_SMART_CARD) transports.append(AuthenticatorTransport::SmartCard);
    return transports;
}

DWORD userVerification(UserVerificationRequirement requirement)
{
    switch (requirement) {
    case UserVerificationRequirement::Required: return WEBAUTHN_USER_VERIFICATION_REQUIREMENT_REQUIRED;
    case UserVerificationRequirement::Preferred: return WEBAUTHN_USER_VERIFICATION_REQUIREMENT_PREFERRED;
    case UserVerificationRequirement::Discouraged: return WEBAUTHN_USER_VERIFICATION_REQUIREMENT_DISCOURAGED;
    }
    return WEBAUTHN_USER_VERIFICATION_REQUIREMENT_ANY;
}

DWORD attachment(std::optional<AuthenticatorAttachment> attachment)
{
    if (!attachment)
        return WEBAUTHN_AUTHENTICATOR_ATTACHMENT_ANY;
    return *attachment == AuthenticatorAttachment::Platform ? WEBAUTHN_AUTHENTICATOR_ATTACHMENT_PLATFORM : WEBAUTHN_AUTHENTICATOR_ATTACHMENT_CROSS_PLATFORM;
}

// Everything the worker thread needs, copied out of the engine's objects (which stay on the main thread).
struct WindowsRequest {
    bool isCreate { false };
    HWND window { nullptr };
    DWORD apiVersion { 0 };
    Vector<uint8_t> clientDataJSON;
    std::wstring relyingPartyID;
    std::wstring relyingPartyName;
    Vector<uint8_t> userID;
    std::wstring userName;
    std::wstring userDisplayName;
    Vector<LONG> algorithms;
    Vector<std::pair<Vector<uint8_t>, DWORD>> credentials; // excluded (create) or allowed (get), with transports
    DWORD timeoutMilliseconds { 300000 };
    DWORD attachment { WEBAUTHN_AUTHENTICATOR_ATTACHMENT_ANY };
    DWORD userVerification { WEBAUTHN_USER_VERIFICATION_REQUIREMENT_PREFERRED };
    DWORD attestation { WEBAUTHN_ATTESTATION_CONVEYANCE_PREFERENCE_NONE };
    bool requireResidentKey { false };
    bool preferResidentKey { false };
    bool privateMode { false };
    std::optional<GUID> cancellationID;

    // Extensions (WebAuthn level 3), as far as this Windows supports them; the page learns from the outputs what was done.
    DWORD largeBlobSupport { WEBAUTHN_LARGE_BLOB_SUPPORT_NONE };          // create
    bool enablePRF { false };                                           // create
    DWORD largeBlobOperation { WEBAUTHN_CRED_LARGE_BLOB_OPERATION_NONE }; // get: read or write
    Vector<uint8_t> largeBlobToWrite;                                   // get
    struct PRFSalt {
        Vector<uint8_t> first;
        std::optional<Vector<uint8_t>> second;
    };
    std::optional<PRFSalt> prfEval;                                     // get: for whichever credential is used
    Vector<std::pair<Vector<uint8_t>, PRFSalt>> prfEvalByCredential;    // get: per allowed credential
};

struct WindowsResult {
    HRESULT hr { E_FAIL };
    String errorName;
    Vector<uint8_t> rawID;
    Vector<uint8_t> attestationObject;
    Vector<uint8_t> authenticatorData;
    Vector<uint8_t> signature;
    Vector<uint8_t> userHandle;
    DWORD usedTransport { 0 };
    DWORD transports { 0 };
    std::optional<bool> residentKey;
    std::optional<bool> largeBlobSupported;                             // create
    std::optional<bool> prfEnabled;                                     // create
    DWORD largeBlobStatus { WEBAUTHN_CRED_LARGE_BLOB_STATUS_NONE };     // get
    Vector<uint8_t> largeBlob;                                          // get: what was read
    std::optional<WindowsRequest::PRFSalt> prfResults;                  // get
};

// Windows supports large blobs from API 5 and PRF (as hmac-secret salts) from the assertion options of API 4.
bool supportsLargeBlob(DWORD apiVersion) { return apiVersion >= WEBAUTHN_API_VERSION_5; }
bool supportsPRF(DWORD apiVersion) { return apiVersion >= WEBAUTHN_API_VERSION_4; }
bool supportsPRFOnCreate(DWORD apiVersion) { return apiVersion >= WEBAUTHN_API_VERSION_6; }

const char* largeBlobStatusName(DWORD status)
{
    switch (status) {
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_NONE: return "none";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_SUCCESS: return "success";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_NOT_SUPPORTED: return "not supported";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_INVALID_DATA: return "invalid data";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_INVALID_PARAMETER: return "invalid parameter";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_NOT_FOUND: return "not found";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_MULTIPLE_CREDENTIALS: return "multiple credentials";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_LACK_OF_SPACE: return "lack of space";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_PLATFORM_ERROR: return "platform error";
    case WEBAUTHN_CRED_LARGE_BLOB_STATUS_AUTHENTICATOR_ERROR: return "authenticator error";
    }
    return "unknown";
}

WEBAUTHN_HMAC_SECRET_SALT toWindowsSalt(WindowsRequest::PRFSalt& salt)
{
    WEBAUTHN_HMAC_SECRET_SALT windowsSalt { };
    windowsSalt.cbFirst = static_cast<DWORD>(salt.first.size());
    windowsSalt.pbFirst = salt.first.mutableSpan().data();
    if (salt.second) {
        windowsSalt.cbSecond = static_cast<DWORD>(salt.second->size());
        windowsSalt.pbSecond = salt.second->mutableSpan().data();
    }
    return windowsSalt;
}

// Runs on the worker thread: Windows' dialogs are up until this returns.
WindowsResult runWindowsRequest(WindowsRequest& request)
{
    auto& api = windowsWebAuthn();
    WindowsResult result;
    GUID* cancellationID = request.cancellationID ? &*request.cancellationID : nullptr;

    WEBAUTHN_CLIENT_DATA clientData { WEBAUTHN_CLIENT_DATA_CURRENT_VERSION, static_cast<DWORD>(request.clientDataJSON.size()), request.clientDataJSON.mutableSpan().data(), WEBAUTHN_HASH_ALGORITHM_SHA_256 };

    Vector<WEBAUTHN_CREDENTIAL_EX> credentials;
    for (auto& [id, transports] : request.credentials)
        credentials.append({ WEBAUTHN_CREDENTIAL_EX_CURRENT_VERSION, static_cast<DWORD>(id.size()), id.mutableSpan().data(), WEBAUTHN_CREDENTIAL_TYPE_PUBLIC_KEY, transports });
    Vector<PWEBAUTHN_CREDENTIAL_EX> credentialPointers;
    for (auto& credential : credentials)
        credentialPointers.append(&credential);
    WEBAUTHN_CREDENTIAL_LIST credentialList { static_cast<DWORD>(credentialPointers.size()), credentialPointers.mutableSpan().data() };

    if (request.isCreate) {
        WEBAUTHN_RP_ENTITY_INFORMATION relyingParty { WEBAUTHN_RP_ENTITY_INFORMATION_CURRENT_VERSION, request.relyingPartyID.c_str(), request.relyingPartyName.c_str(), nullptr };
        WEBAUTHN_USER_ENTITY_INFORMATION user { WEBAUTHN_USER_ENTITY_INFORMATION_CURRENT_VERSION, static_cast<DWORD>(request.userID.size()), request.userID.mutableSpan().data(), request.userName.c_str(), nullptr, request.userDisplayName.c_str() };
        Vector<WEBAUTHN_COSE_CREDENTIAL_PARAMETER> parameters;
        for (auto algorithm : request.algorithms)
            parameters.append({ WEBAUTHN_COSE_CREDENTIAL_PARAMETER_CURRENT_VERSION, WEBAUTHN_CREDENTIAL_TYPE_PUBLIC_KEY, algorithm });
        WEBAUTHN_COSE_CREDENTIAL_PARAMETERS parameterList { static_cast<DWORD>(parameters.size()), parameters.mutableSpan().data() };

        // The newest options structure this Windows understands (it rejects a version it doesn't know).
        WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS options { };
        options.dwVersion = request.apiVersion >= WEBAUTHN_API_VERSION_6 ? WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_6
            : request.apiVersion >= WEBAUTHN_API_VERSION_4 ? WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_5
            : request.apiVersion >= WEBAUTHN_API_VERSION_3 ? WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_4 : WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_3;
        options.dwTimeoutMilliseconds = request.timeoutMilliseconds;
        options.dwAuthenticatorAttachment = request.attachment;
        options.bRequireResidentKey = request.requireResidentKey;
        options.dwUserVerificationRequirement = request.userVerification;
        options.dwAttestationConveyancePreference = request.attestation;
        options.pCancellationId = cancellationID;
        options.pExcludeCredentialList = credentialPointers.isEmpty() ? nullptr : &credentialList;
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_4)
            options.bPreferResidentKey = request.preferResidentKey && !request.requireResidentKey;
        else if (request.preferResidentKey)
            options.bRequireResidentKey = TRUE; // no "preferred" before API 3: a passkey is what the site asked for first
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_5)
            options.bBrowserInPrivateMode = request.privateMode;
        // Windows accepts large blob support only for a passkey it must keep (NTE_INVALID_PARAMETER otherwise).
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_4 && options.bRequireResidentKey)
            options.dwLargeBlobSupport = request.largeBlobSupport;
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_MAKE_CREDENTIAL_OPTIONS_VERSION_6)
            options.bEnablePrf = request.enablePRF;

        PWEBAUTHN_CREDENTIAL_ATTESTATION attestation = nullptr;
        diagnostic("makeCredential: api %lu, options v%lu, window %p, %zu excluded, cancellation id %s, large blob %lu, prf %d", request.apiVersion, options.dwVersion, request.window, credentials.size(), cancellationID ? "yes" : "no", options.dwLargeBlobSupport, options.bEnablePrf);
        result.hr = api.makeCredential(request.window, &relyingParty, &user, &parameterList, &clientData, &options, &attestation);
        diagnostic("makeCredential returned 0x%08lx", static_cast<unsigned long>(result.hr));
        if (SUCCEEDED(result.hr) && attestation) {
            result.rawID = toBytes(attestation->pbCredentialId, attestation->cbCredentialId);
            result.attestationObject = toBytes(attestation->pbAttestationObject, attestation->cbAttestationObject);
            result.authenticatorData = toBytes(attestation->pbAuthenticatorData, attestation->cbAuthenticatorData);
            if (attestation->dwVersion >= WEBAUTHN_CREDENTIAL_ATTESTATION_VERSION_3)
                result.usedTransport = attestation->dwUsedTransport;
            if (attestation->dwVersion >= WEBAUTHN_CREDENTIAL_ATTESTATION_VERSION_4) {
                result.residentKey = !!attestation->bResidentKey;
                if (request.largeBlobSupport != WEBAUTHN_LARGE_BLOB_SUPPORT_NONE)
                    result.largeBlobSupported = options.dwLargeBlobSupport != WEBAUTHN_LARGE_BLOB_SUPPORT_NONE && attestation->bLargeBlobSupported;
            }
            if (request.enablePRF && options.bEnablePrf && attestation->dwVersion >= WEBAUTHN_CREDENTIAL_ATTESTATION_VERSION_5)
                result.prfEnabled = !!attestation->bPrfEnabled;
            diagnostic("makeCredential extensions: large blob supported %d, prf enabled %d", result.largeBlobSupported.value_or(false), result.prfEnabled.value_or(false));
            result.transports = attestation->dwVersion >= WEBAUTHN_CREDENTIAL_ATTESTATION_VERSION_8 && attestation->dwTransports ? attestation->dwTransports : result.usedTransport;
        }
        if (attestation)
            api.freeCredentialAttestation(attestation);
    } else {
        WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS options { };
        options.dwVersion = request.apiVersion >= WEBAUTHN_API_VERSION_4 ? WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_6
            : request.apiVersion >= WEBAUTHN_API_VERSION_3 ? WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_5 : WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_4;
        options.dwTimeoutMilliseconds = request.timeoutMilliseconds;
        options.dwAuthenticatorAttachment = request.attachment;
        options.dwUserVerificationRequirement = request.userVerification;
        options.pCancellationId = cancellationID;
        options.pAllowCredentialList = credentialPointers.isEmpty() ? nullptr : &credentialList;
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_6)
            options.bBrowserInPrivateMode = request.privateMode;
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_5 && supportsLargeBlob(request.apiVersion)) {
            options.dwCredLargeBlobOperation = request.largeBlobOperation;
            if (request.largeBlobOperation == WEBAUTHN_CRED_LARGE_BLOB_OPERATION_SET) {
                options.cbCredLargeBlob = static_cast<DWORD>(request.largeBlobToWrite.size());
                options.pbCredLargeBlob = request.largeBlobToWrite.mutableSpan().data();
            }
        }
        // PRF: Windows turns the page's values into hmac-secret salts as the spec says (SHA-256 of "WebAuthn PRF", 0, value).
        WEBAUTHN_HMAC_SECRET_SALT globalSalt { };
        Vector<WEBAUTHN_HMAC_SECRET_SALT> credentialSalts;
        Vector<WEBAUTHN_CRED_WITH_HMAC_SECRET_SALT> saltsByCredential;
        WEBAUTHN_HMAC_SECRET_SALT_VALUES saltValues { };
        if (options.dwVersion >= WEBAUTHN_AUTHENTICATOR_GET_ASSERTION_OPTIONS_VERSION_6 && (request.prfEval || !request.prfEvalByCredential.isEmpty())) {
            if (request.prfEval) {
                globalSalt = toWindowsSalt(*request.prfEval);
                saltValues.pGlobalHmacSalt = &globalSalt;
            }
            credentialSalts.reserveCapacity(request.prfEvalByCredential.size()); // stable addresses for the pointers below
            for (auto& [id, salt] : request.prfEvalByCredential) {
                credentialSalts.append(toWindowsSalt(salt));
                saltsByCredential.append({ static_cast<DWORD>(id.size()), id.mutableSpan().data(), &credentialSalts.last() });
            }
            saltValues.cCredWithHmacSecretSaltList = static_cast<DWORD>(saltsByCredential.size());
            saltValues.pCredWithHmacSecretSaltList = saltsByCredential.isEmpty() ? nullptr : saltsByCredential.mutableSpan().data();
            options.pHmacSecretSaltValues = &saltValues;
        }

        PWEBAUTHN_ASSERTION assertion = nullptr;
        diagnostic("getAssertion: api %lu, options v%lu, window %p, %zu allowed, cancellation id %s, large blob operation %lu, prf %s", request.apiVersion, options.dwVersion, request.window, credentials.size(), cancellationID ? "yes" : "no", options.dwCredLargeBlobOperation, options.pHmacSecretSaltValues ? "yes" : "no");
        result.hr = api.getAssertion(request.window, request.relyingPartyID.c_str(), &clientData, &options, &assertion);
        diagnostic("getAssertion returned 0x%08lx", static_cast<unsigned long>(result.hr));
        if (SUCCEEDED(result.hr) && assertion) {
            result.rawID = toBytes(assertion->Credential.pbId, assertion->Credential.cbId);
            result.authenticatorData = toBytes(assertion->pbAuthenticatorData, assertion->cbAuthenticatorData);
            result.signature = toBytes(assertion->pbSignature, assertion->cbSignature);
            result.userHandle = toBytes(assertion->pbUserId, assertion->cbUserId);
            if (assertion->dwVersion >= WEBAUTHN_ASSERTION_VERSION_4)
                result.usedTransport = assertion->dwUsedTransport;
            if (assertion->dwVersion >= WEBAUTHN_ASSERTION_VERSION_2 && options.dwCredLargeBlobOperation != WEBAUTHN_CRED_LARGE_BLOB_OPERATION_NONE) {
                result.largeBlobStatus = assertion->dwCredLargeBlobStatus;
                if (result.largeBlobStatus == WEBAUTHN_CRED_LARGE_BLOB_STATUS_SUCCESS)
                    result.largeBlob = toBytes(assertion->pbCredLargeBlob, assertion->cbCredLargeBlob);
            }
            if (assertion->dwVersion >= WEBAUTHN_ASSERTION_VERSION_3 && options.pHmacSecretSaltValues && assertion->pHmacSecret && assertion->pHmacSecret->cbFirst) {
                WindowsRequest::PRFSalt values { toBytes(assertion->pHmacSecret->pbFirst, assertion->pHmacSecret->cbFirst), std::nullopt };
                if (assertion->pHmacSecret->cbSecond)
                    values.second = toBytes(assertion->pHmacSecret->pbSecond, assertion->pHmacSecret->cbSecond);
                result.prfResults = WTF::move(values);
            }
            // Sizes and status only: never the blob or the PRF values.
            diagnostic("getAssertion extensions: assertion v%lu, large blob status %s (%zu bytes), prf results %s", assertion->dwVersion, largeBlobStatusName(result.largeBlobStatus), result.largeBlob.size(), result.prfResults ? "yes" : "no");
        }
        if (assertion)
            api.freeAssertion(assertion);
    }

    if (FAILED(result.hr) && api.getErrorName) {
        if (auto name = api.getErrorName(result.hr))
            result.errorName = String(std::span { reinterpret_cast<const char16_t*>(name), wcslen(name) });
    }
    return result;
}

// The page's error for a failed request, as Chrome and Edge report Windows' errors.
ExceptionData exceptionForWindowsError(HRESULT hr, const String& errorName)
{
    switch (hr) {
    case NTE_EXISTS:
        return { ExceptionCode::InvalidStateError, "The authenticator already holds a credential for this account."_s };
    case NTE_NOT_SUPPORTED:
        return { ExceptionCode::NotSupportedError, "The request isn't supported by Windows or the authenticator."_s };
    case NTE_INVALID_PARAMETER:
        return { ExceptionCode::NotSupportedError, "The request's options aren't valid for Windows' WebAuthn API."_s };
    case NTE_TOKEN_KEYSET_STORAGE_FULL:
        return { ExceptionCode::ConstraintError, "The authenticator has no room for another credential."_s };
    default:
        RELEASE_LOG_ERROR(WebAuthn, "Windows WebAuthn request failed: 0x%08lx %s", static_cast<unsigned long>(hr), makeUTF8CString(errorName).data());
        return { ExceptionCode::NotAllowedError, "The operation either timed out or was not allowed."_s };
    }
}

// A passkey that Windows Hello saved for a request the page no longer waits for (it aborted, navigated or closed
// before the user finished Windows' dialog). The site never received it, so it could never be used or removed from
// the site's side: delete it from Windows Hello. Passkeys saved on a phone or security key can't be deleted from here.
void deleteAbandonedPlatformCredential(Vector<uint8_t>&& credentialID)
{
    auto& api = windowsWebAuthn();
    if (!api.deletePlatformCredential || credentialID.isEmpty()) {
        RELEASE_LOG_ERROR(WebAuthn, "Windows saved a passkey after its request was aborted, and this Windows can't delete it");
        return;
    }
    Thread::create("WebAuthn cleanup"_s, [credentialID = WTF::move(credentialID)] {
        HRESULT hr = windowsWebAuthn().deletePlatformCredential(credentialID.size(), credentialID.span().data());
        diagnostic("deleted a passkey saved after its request was aborted: 0x%08lx", static_cast<unsigned long>(hr));
        if (FAILED(hr))
            RELEASE_LOG_ERROR(WebAuthn, "Deleting a passkey saved after its request was aborted failed: 0x%08lx", static_cast<unsigned long>(hr));
    })->detach();
}

} // namespace

void WebAuthenticatorCoordinatorProxy::performRequest(WebAuthenticationRequestData&& data, RequestCompletionHandler&& handler)
{
    auto& api = windowsWebAuthn();
    if (!api.isAvailable())
        return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::NotSupportedError, "Web Authentication needs Windows 10 version 1903 or later."_s });

    RefPtr webPageProxy = m_webPageProxy.get();
    if (!webPageProxy || !data.frameInfo)
        return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::InvalidStateError });

    // The UI process checks the caller itself rather than trusting the web process: a secure origin, and a relying
    // party that is its own site (or a related origin the relying party lists in /.well-known/webauthn).
    auto callerOrigin = data.callerOrigin();
    Ref origin = callerOrigin.securityOrigin();
    if (!origin->isPotentiallyTrustworthy())
        return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::SecurityError, "Web Authentication needs a secure (https) page."_s });

    String relyingPartyIdentifier = WTF::switchOn(data.options, [](const PublicKeyCredentialCreationOptions& options) {
        return options.rp.id;
    }, [](const PublicKeyCredentialRequestOptions& options) {
        return options.rpId;
    });
    if (relyingPartyIdentifier.isEmpty())
        relyingPartyIdentifier = callerOrigin.host();

    if (origin->isMatchingRegistrableDomainSuffix(relyingPartyIdentifier))
        return performRequestOnWindows(WTF::move(data), WTF::move(relyingPartyIdentifier), WTF::move(handler));

    RelatedOriginsValidation::validate(*webPageProxy, callerOrigin, relyingPartyIdentifier, [weakThis = WeakPtr { *this }, data = WTF::move(data), relyingPartyIdentifier, handler = WTF::move(handler)](RelatedOriginsValidation::Result&& result) mutable {
        RefPtr protectedThis = weakThis.get();
        if (!protectedThis)
            return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::InvalidStateError });
        if (!result.isRelated)
            return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::SecurityError, "The relying party ID is not a registrable domain suffix of, nor equal to the current domain."_s });
        protectedThis->performRequestOnWindows(WTF::move(data), WTF::move(relyingPartyIdentifier), WTF::move(handler));
    });
}

void WebAuthenticatorCoordinatorProxy::performRequestOnWindows(WebAuthenticationRequestData&& data, String&& relyingPartyIdentifier, RequestCompletionHandler&& handler)
{
    auto& api = windowsWebAuthn();
    RefPtr webPageProxy = m_webPageProxy.get();
    if (!webPageProxy)
        return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::InvalidStateError });

    // Windows runs one ceremony at a time; a page asking again while its dialog is up gets the usual answer.
    if (m_windowsCompletionHandler)
        return handler({ }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::NotAllowedError, "A request is already pending."_s });

    WindowsRequest request;
    request.apiVersion = api.apiVersion;
    // Windows' dialogs are owned by the browser window, so they open over it and keep it from being used meanwhile.
    request.window = GetAncestor(reinterpret_cast<HWND>(webPageProxy->viewWidget()), GA_ROOT);
    request.relyingPartyID = toWide(relyingPartyIdentifier);
    request.privateMode = !webPageProxy->websiteDataStore().isPersistent();

    WebAuthn::Scope scope = data.parentOrigin ? WebAuthn::Scope::CrossOrigin : WebAuthn::Scope::SameOrigin;
    auto topOrigin = data.parentOrigin ? data.parentOrigin->toString() : nullString();
    Ref callerOrigin = data.callerOrigin().securityOrigin();
    RefPtr<ArrayBuffer> clientDataJSON;
    std::optional<bool> wantsCredentialProperties;
    std::optional<UserVerificationRequirement> userVerificationRequirement;
    // Which extension outputs the page gets: one for each extension it asked for, saying what was done.
    struct WantedOutputs {
        bool largeBlobSupport { false }; // create
        bool largeBlobRead { false };    // get
        bool largeBlobWrite { false };   // get
        bool prf { false };
    } wanted;

    WTF::switchOn(data.options, [&](const PublicKeyCredentialCreationOptions& options) {
        clientDataJSON = buildClientDataJson(ClientDataType::Create, options.challenge, callerOrigin.get(), scope, topOrigin);
        request.isCreate = true;
        request.relyingPartyName = toWide(options.rp.name.isEmpty() ? relyingPartyIdentifier : options.rp.name);
        request.userID = toBytes(options.user.id.span());
        request.userName = toWide(options.user.name);
        request.userDisplayName = toWide(options.user.displayName);
        for (auto& parameter : options.pubKeyCredParams)
            request.algorithms.append(static_cast<LONG>(parameter.alg));
        for (auto& descriptor : options.excludeCredentials)
            request.credentials.append({ toBytes(descriptor.id.span()), transportBits(descriptor.transports, api.apiVersion) });
        if (options.timeout)
            request.timeoutMilliseconds = *options.timeout;
        if (auto& selection = options.authenticatorSelection) {
            request.attachment = attachment(selection->authenticatorAttachment);
            userVerificationRequirement = selection->userVerification;
            auto residentKey = selection->residentKey.value_or(selection->requireResidentKey ? ResidentKeyRequirement::Required : ResidentKeyRequirement::Discouraged);
            request.requireResidentKey = residentKey == ResidentKeyRequirement::Required;
            request.preferResidentKey = residentKey == ResidentKeyRequirement::Preferred;
        }
        switch (options.attestation) {
        case AttestationConveyancePreference::Indirect: request.attestation = WEBAUTHN_ATTESTATION_CONVEYANCE_PREFERENCE_INDIRECT; break;
        case AttestationConveyancePreference::Direct: request.attestation = WEBAUTHN_ATTESTATION_CONVEYANCE_PREFERENCE_DIRECT; break;
        // Enterprise attestation needs the relying party on a managed allowlist; without one it is "none" (spec).
        default: request.attestation = WEBAUTHN_ATTESTATION_CONVEYANCE_PREFERENCE_NONE; break;
        }
        if (options.extensions && options.extensions->credProps && *options.extensions->credProps)
            wantsCredentialProperties = request.requireResidentKey;
        if (options.extensions && options.extensions->largeBlob) {
            // (The page's support is "required" or "preferred"; WebCore has already refused read and write here.)
            wanted.largeBlobSupport = true;
            if (supportsLargeBlob(api.apiVersion))
                request.largeBlobSupport = options.extensions->largeBlob->support == "required"_s ? WEBAUTHN_LARGE_BLOB_SUPPORT_REQUIRED : WEBAUTHN_LARGE_BLOB_SUPPORT_PREFERRED;
        }
        if (options.extensions && options.extensions->prf) {
            wanted.prf = true;
            request.enablePRF = supportsPRFOnCreate(api.apiVersion);
        }
    }, [&](const PublicKeyCredentialRequestOptions& options) {
        clientDataJSON = buildClientDataJson(ClientDataType::Get, options.challenge, callerOrigin.get(), scope, topOrigin);
        for (auto& descriptor : options.allowCredentials)
            request.credentials.append({ toBytes(descriptor.id.span()), transportBits(descriptor.transports, api.apiVersion) });
        if (options.timeout)
            request.timeoutMilliseconds = *options.timeout;
        request.attachment = attachment(options.authenticatorAttachment);
        userVerificationRequirement = options.userVerification;
        const AuthenticationExtensionsClientInputs* extensions = options.extensions ? &*options.extensions : nullptr;
        if (extensions && extensions->largeBlob) {
            auto& largeBlob = extensions->largeBlob;
            // WebCore has already refused "support" here, and read together with write.
            if (largeBlob->read && *largeBlob->read) {
                wanted.largeBlobRead = true;
                if (supportsLargeBlob(api.apiVersion))
                    request.largeBlobOperation = WEBAUTHN_CRED_LARGE_BLOB_OPERATION_GET;
            } else if (largeBlob->write) {
                wanted.largeBlobWrite = true;
                if (supportsLargeBlob(api.apiVersion)) {
                    request.largeBlobOperation = WEBAUTHN_CRED_LARGE_BLOB_OPERATION_SET;
                    request.largeBlobToWrite = toBytes(largeBlob->write->span());
                }
            }
        }
        if (extensions && extensions->prf) {
            auto& prf = extensions->prf;
            wanted.prf = true;
            auto salt = [](const AuthenticationExtensionsClientInputs::PRFValues& values) {
                WindowsRequest::PRFSalt converted { toBytes(values.first.span()), std::nullopt };
                if (values.second)
                    converted.second = toBytes(values.second->span());
                return converted;
            };
            if (supportsPRF(api.apiVersion)) {
                if (prf->eval)
                    request.prfEval = salt(*prf->eval);
                // Keyed by the credential ID in base64url, as the spec says (WebCore checks them against allowCredentials).
                if (prf->evalByCredential) {
                    for (auto& entry : *prf->evalByCredential) {
                        if (auto id = base64URLDecode(entry.key))
                            request.prfEvalByCredential.append({ WTF::move(*id), salt(entry.value) });
                    }
                }
            }
        }
    });
    request.userVerification = userVerification(userVerificationRequirement.value_or(UserVerificationRequirement::Preferred));
    request.timeoutMilliseconds = std::clamp<DWORD>(request.timeoutMilliseconds, 30000, 600000);
    request.clientDataJSON = toBytes(clientDataJSON->span());

    GUID cancellationID { };
    HRESULT cancellationHR = api.getCancellationId ? api.getCancellationId(&cancellationID) : E_NOTIMPL;
    diagnostic("request %s for a page (private %d); WebAuthNGetCancellationId 0x%08lx", request.isCreate ? "create" : "get", request.privateMode, static_cast<unsigned long>(cancellationHR));
    if (SUCCEEDED(cancellationHR)) {
        request.cancellationID = cancellationID;
        memcpySpan(std::span { m_windowsCancellationID }, asByteSpan(cancellationID));
        m_windowsHasCancellationID = true;
    } else
        m_windowsHasCancellationID = false;

    auto requestID = ++m_windowsRequestID;
    m_windowsCompletionHandler = WTF::move(handler);
    bool isCreate = request.isCreate;

    Thread::create("WebAuthn"_s, [request = WTF::move(request), weakThis = WeakPtr { *this }, requestID, isCreate, clientDataJSON = WTF::move(clientDataJSON), wantsCredentialProperties, wanted]() mutable {
        auto result = runWindowsRequest(request);
        callOnMainRunLoop([weakThis = WTF::move(weakThis), requestID, isCreate, result = WTF::move(result), clientDataJSON = WTF::move(clientDataJSON), wantsCredentialProperties, wanted]() mutable {
            RefPtr protectedThis = weakThis.get();
            // Nobody waits for this result any more (the page aborted, navigated or closed meanwhile). Windows honours
            // a cancel on its own, but should it still save a Windows Hello passkey, delete it (see the function).
            bool abandoned = !protectedThis || requestID != protectedThis->m_windowsRequestID || !protectedThis->m_windowsCompletionHandler;
            if (abandoned) {
                diagnostic("result for an abandoned %s request: 0x%08lx, transport 0x%lx", isCreate ? "create" : "get", static_cast<unsigned long>(result.hr), result.usedTransport);
                if (isCreate && SUCCEEDED(result.hr) && (result.usedTransport & WEBAUTHN_CTAP_TRANSPORT_INTERNAL))
                    deleteAbandonedPlatformCredential(WTF::move(result.rawID));
                return;
            }
            if (FAILED(result.hr))
                return protectedThis->finishWindowsRequest(requestID, { }, (AuthenticatorAttachment)0, exceptionForWindowsError(result.hr, result.errorName));

            AuthenticatorResponseData response;
            response.isAuthenticatorAttestationResponse = isCreate;
            response.rawId = toArrayBuffer(result.rawID);
            response.clientDataJSON = WTF::move(clientDataJSON);
            AuthenticationExtensionsClientOutputs outputs;
            bool hasOutputs = false;
            auto prfResults = [&] {
                AuthenticationExtensionsClientOutputs::PRFOutputs prf;
                if (result.prfResults) {
                    RefPtr<ArrayBuffer> second;
                    if (result.prfResults->second)
                        second = ArrayBuffer::create(result.prfResults->second->span());
                    prf.results = AuthenticationExtensionsClientOutputs::PRFValues { ArrayBuffer::create(result.prfResults->first.span()), WTF::move(second) };
                }
                return prf;
            };
            if (isCreate) {
                response.attestationObject = toArrayBuffer(result.attestationObject);
                response.transports = transportsFromBits(result.transports);
                if (wantsCredentialProperties) {
                    outputs.credProps = CredentialPropertiesOutput { result.residentKey.value_or(*wantsCredentialProperties) };
                    hasOutputs = true;
                }
                if (wanted.largeBlobSupport) {
                    outputs.largeBlob = AuthenticationExtensionsClientOutputs::LargeBlobOutputs { result.largeBlobSupported.value_or(false), nullptr, std::nullopt };
                    hasOutputs = true;
                }
                if (wanted.prf) {
                    auto prf = prfResults();
                    prf.enabled = result.prfEnabled.value_or(false);
                    outputs.prf = WTF::move(prf);
                    hasOutputs = true;
                }
            } else {
                response.authenticatorData = toArrayBuffer(result.authenticatorData);
                response.signature = toArrayBuffer(result.signature);
                if (!result.userHandle.isEmpty())
                    response.userHandle = toArrayBuffer(result.userHandle);
                // Read: the blob, or no blob when there's none or it couldn't be read. Write: whether it was written.
                if (wanted.largeBlobRead) {
                    AuthenticationExtensionsClientOutputs::LargeBlobOutputs largeBlob;
                    if (result.largeBlobStatus == WEBAUTHN_CRED_LARGE_BLOB_STATUS_SUCCESS)
                        largeBlob.blob = ArrayBuffer::create(result.largeBlob.span());
                    outputs.largeBlob = WTF::move(largeBlob);
                    hasOutputs = true;
                } else if (wanted.largeBlobWrite) {
                    outputs.largeBlob = AuthenticationExtensionsClientOutputs::LargeBlobOutputs { std::nullopt, nullptr, result.largeBlobStatus == WEBAUTHN_CRED_LARGE_BLOB_STATUS_SUCCESS };
                    hasOutputs = true;
                }
                if (wanted.prf) {
                    outputs.prf = prfResults();
                    hasOutputs = true;
                }
            }
            if (hasOutputs)
                response.extensionOutputs = WTF::move(outputs);
            auto attachment = result.usedTransport & WEBAUTHN_CTAP_TRANSPORT_INTERNAL ? AuthenticatorAttachment::Platform : AuthenticatorAttachment::CrossPlatform;
            protectedThis->finishWindowsRequest(requestID, response, attachment, { });
        });
    })->detach();
}

void WebAuthenticatorCoordinatorProxy::finishWindowsRequest(uint64_t requestID, const AuthenticatorResponseData& response, AuthenticatorAttachment attachment, const ExceptionData& exception)
{
    if (requestID != m_windowsRequestID || !m_windowsCompletionHandler)
        return;
    m_windowsHasCancellationID = false;
    auto handler = std::exchange(m_windowsCompletionHandler, nullptr);
    handler(response, attachment, exception);
}

void WebAuthenticatorCoordinatorProxy::cancel(CompletionHandler<void()>&& handler)
{
    // The page aborted (AbortController), navigated or closed. Windows is asked to cancel. On Windows 11 (API 9) a
    // dialog at its PIN step closes at once; its first screen stays until the user acts, and then ends as cancelled
    // without saving anything. So the page gets its answer now, as the spec expects for an abort. Whatever Windows
    // returns later is dropped, and a Windows Hello passkey it saved anyway is deleted (performRequest's callback).
    diagnostic("cancel: pending %d, cancellation id %d", !!m_windowsCompletionHandler, m_windowsHasCancellationID);
    if (m_windowsCompletionHandler && m_windowsHasCancellationID) {
        auto& api = windowsWebAuthn();
        if (api.cancelCurrentOperation) {
            GUID cancellationID;
            memcpySpan(asMutableByteSpan(cancellationID), std::span { m_windowsCancellationID });
            HRESULT hr = api.cancelCurrentOperation(&cancellationID);
            diagnostic("WebAuthNCancelCurrentOperation returned 0x%08lx", static_cast<unsigned long>(hr));
        }
    }
    if (m_windowsCompletionHandler)
        finishWindowsRequest(m_windowsRequestID, { }, (AuthenticatorAttachment)0, ExceptionData { ExceptionCode::NotAllowedError, "The operation was aborted."_s });
    handler();
}

void WebAuthenticatorCoordinatorProxy::isUserVerifyingPlatformAuthenticatorAvailable(IPC::Connection&, IPC::Untrusted<SecurityOriginData>&&, QueryCompletionHandler&& handler)
{
    // Windows Hello set up (a PIN, face or fingerprint): sites then offer "Sign in with a passkey".
    auto& api = windowsWebAuthn();
    BOOL available = FALSE;
    if (api.isUserVerifyingPlatformAuthenticatorAvailable && FAILED(api.isUserVerifyingPlatformAuthenticatorAvailable(&available)))
        available = FALSE;
    handler(!!available);
}

void WebAuthenticatorCoordinatorProxy::isConditionalMediationAvailable(IPC::Connection&, IPC::Untrusted<SecurityOriginData>&&, QueryCompletionHandler&& handler)
{
    // Passkeys offered in a sign-in field's autofill: Windows has no API for that yet.
    handler(false);
}

void WebAuthenticatorCoordinatorProxy::getClientCapabilities(IPC::Connection&, IPC::Untrusted<SecurityOriginData>&&, CapabilitiesCompletionHandler&& handler)
{
    auto& api = windowsWebAuthn();
    BOOL platform = FALSE;
    if (!api.isUserVerifyingPlatformAuthenticatorAvailable || FAILED(api.isUserVerifyingPlatformAuthenticatorAvailable(&platform)))
        platform = FALSE;
    Vector<KeyValuePair<String, bool>> capabilities {
        { "conditionalCreate"_s, false },
        { "conditionalGet"_s, false },
        { "extension:credProps"_s, api.isAvailable() },
        { "extension:largeBlob"_s, api.isAvailable() && supportsLargeBlob(api.apiVersion) },
        { "extension:prf"_s, api.isAvailable() && supportsPRF(api.apiVersion) },
        { "hybridTransport"_s, api.isAvailable() && api.apiVersion >= WEBAUTHN_API_VERSION_6 },
        { "passkeyPlatformAuthenticator"_s, !!platform },
        { "relatedOrigins"_s, true },
        { "signalAllAcceptedCredentials"_s, false },
        { "signalCurrentUserDetails"_s, false },
        { "signalUnknownCredential"_s, false },
        { "userVerifyingPlatformAuthenticator"_s, !!platform },
    };
    handler(WTF::move(capabilities));
}

// Windows has no API for a site to tell the authenticator about removed or renamed credentials: accepted, no effect
// (as the capabilities above say), so sites that send them anyway don't see an error.
void WebAuthenticatorCoordinatorProxy::signalUnknownCredential(IPC::Connection&, IPC::Untrusted<SecurityOriginData>&&, UnknownCredentialOptions&&, CompletionHandler<void(std::optional<ExceptionData>)>&& handler)
{
    handler(std::nullopt);
}

void WebAuthenticatorCoordinatorProxy::signalAllAcceptedCredentials(IPC::Connection&, IPC::Untrusted<SecurityOriginData>&&, AllAcceptedCredentialsOptions&&, CompletionHandler<void(std::optional<ExceptionData>)>&& handler)
{
    handler(std::nullopt);
}

void WebAuthenticatorCoordinatorProxy::signalCurrentUserDetails(IPC::Connection&, IPC::Untrusted<SecurityOriginData>&&, CurrentUserDetailsOptions&&, CompletionHandler<void(std::optional<ExceptionData>)>&& handler)
{
    handler(std::nullopt);
}

} // namespace WebKit

#endif // ENABLE(WEB_AUTHN) && PLATFORM(WIN)
