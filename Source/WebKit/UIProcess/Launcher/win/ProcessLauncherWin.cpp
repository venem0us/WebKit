/*
 * Copyright (C) 2010 Apple Inc. All rights reserved.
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
#include "ProcessLauncher.h"

#include "Connection.h"
#include "IPCUtilities.h"
#include "Logging.h"
#include <aclapi.h>
#include <shlwapi.h>
#include <wtf/RunLoop.h>
#include <wtf/StdLibExtras.h>
#include <wtf/Vector.h>
#include <wtf/text/StringBuilder.h>

namespace WebKit {

// Glass: how the helper processes are started on Windows.
// - They inherit only the handles they need (the IPC handle, and the std handles of a diagnostic run), not every
//   inheritable handle of the browser.
// - Web processes run in a job object that ends them when the browser goes away and stops them changing the desktop,
//   display or system settings, or logging the user off.
// - They can't start processes (GStreamer then scans its plugins in-process when its registry is stale), and don't
//   load DLLs from network shares or low-integrity files. Web processes also turn off the legacy ways other programs
//   inject code (AppInit DLLs, global hooks, Winsock LSPs) and fail fast on a bad handle.
// - With GLASS_LOW_INTEGRITY=1 (the embedder sets it), web processes run at low integrity: they can't write the user's
//   files or registry, or open the browser's processes. The embedder gives them a folder they may write in through
//   GLASS_WEB_TEMP and GLASS_WEB_CRASH_DIR (WebProcessMainWin.cpp). Handles reach them by push (ConnectionWin.cpp).
// - With GLASS_RESTRICTED_TOKEN=1 as well, their token is also restricted, so they can't read the user's files either
//   (restrictedTokenFrom below).
// GLASS_LAUNCH_POLICY=off starts them the old way (for diagnosing a problem these cause).

static bool isLaunchPolicyEnabled()
{
    static const bool enabled = [] {
        wchar_t value[8] { };
        DWORD length = ::GetEnvironmentVariableW(L"GLASS_LAUNCH_POLICY", value, std::size(value));
        return !(length && length < std::size(value) && !_wcsicmp(value, L"off"));
    }();
    return enabled;
}

static bool isLowIntegrityRequested()
{
    static const bool requested = [] {
        wchar_t value[8] { };
        DWORD length = ::GetEnvironmentVariableW(L"GLASS_LOW_INTEGRITY", value, std::size(value));
        return length && length < std::size(value) && !wcscmp(value, L"1");
    }();
    return requested;
}

// GLASS_RESTRICTED_TOKEN=1 (with GLASS_LOW_INTEGRITY=1; the embedder sets both): web processes also get a restricted
// token, like the level Chrome gives its GPU process. Every group but Everyone, Users and the logon session becomes
// deny-only, all privileges but bypass-traverse-checking go, and every access must also be allowed to one of the
// restricting SIDs Everyone, Users, RESTRICTED (S-1-5-12) and the logon session. The user's own SID isn't one of them,
// so files only the user may read (the whole profile, the per-user install folder) are closed to web processes;
// system files stay open. The embedder grants RESTRICTED what web processes still need.
static bool isRestrictedTokenRequested()
{
    static const bool requested = [] {
        wchar_t value[8] { };
        DWORD length = ::GetEnvironmentVariableW(L"GLASS_RESTRICTED_TOKEN", value, std::size(value));
        return length && length < std::size(value) && !wcscmp(value, L"1");
    }();
    return requested;
}

static Vector<uint8_t> tokenInformation(HANDLE token, TOKEN_INFORMATION_CLASS informationClass)
{
    DWORD size = 0;
    ::GetTokenInformation(token, informationClass, nullptr, 0, &size);
    Vector<uint8_t> buffer(size);
    if (!size || !::GetTokenInformation(token, informationClass, buffer.mutableSpan().data(), size, &size))
        return { };
    return buffer;
}

// A restricted copy of `token` as described above; null if it can't be made.
static HANDLE restrictedTokenFrom(HANDLE token)
{
    auto groupsBuffer = tokenInformation(token, TokenGroups);
    if (groupsBuffer.isEmpty())
        return nullptr;
    auto* groups = reinterpret_cast<TOKEN_GROUPS*>(groupsBuffer.mutableSpan().data());

    SID_IDENTIFIER_AUTHORITY worldAuthority = SECURITY_WORLD_SID_AUTHORITY;
    SID_IDENTIFIER_AUTHORITY ntAuthority = SECURITY_NT_AUTHORITY;
    PSID everyone = nullptr, users = nullptr, restricted = nullptr;
    bool ok = ::AllocateAndInitializeSid(&worldAuthority, 1, SECURITY_WORLD_RID, 0, 0, 0, 0, 0, 0, 0, &everyone)
        && ::AllocateAndInitializeSid(&ntAuthority, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_USERS, 0, 0, 0, 0, 0, 0, &users)
        && ::AllocateAndInitializeSid(&ntAuthority, 1, SECURITY_RESTRICTED_CODE_RID, 0, 0, 0, 0, 0, 0, 0, &restricted);

    HANDLE restrictedToken = nullptr;
    if (ok) {
        Vector<SID_AND_ATTRIBUTES> denyOnly;
        PSID logonSession = nullptr;
        for (DWORD i = 0; i < groups->GroupCount; ++i) {
            auto& group = groups->Groups[i];
            if (group.Attributes & SE_GROUP_INTEGRITY)
                continue;
            if (group.Attributes & SE_GROUP_LOGON_ID) {
                logonSession = group.Sid;
                continue;
            }
            if (::EqualSid(group.Sid, everyone) || ::EqualSid(group.Sid, users))
                continue;
            denyOnly.append({ group.Sid, 0 });
        }
        Vector<SID_AND_ATTRIBUTES> restricting { { everyone, 0 }, { users, 0 }, { restricted, 0 } };
        if (logonSession)
            restricting.append({ logonSession, 0 });
        ok = ::CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, denyOnly.size(), denyOnly.mutableSpan().data(), 0, nullptr,
            restricting.size(), restricting.mutableSpan().data(), &restrictedToken);
    }

    // Objects the web process creates (its threads, events, sections) get the token's default DACL. A restricted token
    // also needs a restricting SID in it to open them again, so RESTRICTED gets full access to them as well.
    if (ok) {
        auto daclBuffer = tokenInformation(restrictedToken, TokenDefaultDacl);
        auto* defaultDacl = daclBuffer.isEmpty() ? nullptr : reinterpret_cast<TOKEN_DEFAULT_DACL*>(daclBuffer.mutableSpan().data());
        EXPLICIT_ACCESSW access { };
        access.grfAccessPermissions = GENERIC_ALL;
        access.grfAccessMode = GRANT_ACCESS;
        access.grfInheritance = NO_INHERITANCE;
        access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        access.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
        access.Trustee.ptstrName = static_cast<LPWSTR>(restricted);
        PACL newDacl = nullptr;
        ok = ::SetEntriesInAclW(1, &access, defaultDacl ? defaultDacl->DefaultDacl : nullptr, &newDacl) == ERROR_SUCCESS;
        if (ok) {
            TOKEN_DEFAULT_DACL dacl { newDacl };
            ok = ::SetTokenInformation(restrictedToken, TokenDefaultDacl, &dacl, sizeof(dacl));
            ::LocalFree(newDacl);
        }
    }

    if (!ok) {
        RELEASE_LOG_ERROR(Process, "Couldn't make a restricted token for a web process (%lu); using the low-integrity one", ::GetLastError());
        if (restrictedToken)
            ::CloseHandle(restrictedToken);
        restrictedToken = nullptr;
    }
    for (PSID sid : { everyone, users, restricted }) {
        if (sid)
            ::FreeSid(sid);
    }
    return restrictedToken;
}

// A copy of this process's token at low integrity (and restricted, if asked), for web processes; null if not requested
// or if it can't be made. Lowering and restricting the copy need no privilege, and CreateProcessAsUser accepts it:
// it's a restricted version of our own.
static HANDLE lowIntegrityTokenFor(ProcessLauncher::ProcessType processType)
{
    if (processType != ProcessLauncher::ProcessType::Web || !isLowIntegrityRequested())
        return nullptr;
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY | TOKEN_ADJUST_DEFAULT, &token))
        return nullptr;
    HANDLE lowToken = isRestrictedTokenRequested() ? restrictedTokenFrom(token) : nullptr;
    bool ok = lowToken || ::DuplicateTokenEx(token, 0, nullptr, SecurityImpersonation, TokenPrimary, &lowToken);
    ::CloseHandle(token);
    if (!ok)
        return nullptr;

    SID_IDENTIFIER_AUTHORITY mandatoryLabel = SECURITY_MANDATORY_LABEL_AUTHORITY;
    PSID lowSid = nullptr;
    ok = ::AllocateAndInitializeSid(&mandatoryLabel, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0, &lowSid);
    if (ok) {
        TOKEN_MANDATORY_LABEL label { };
        label.Label.Attributes = SE_GROUP_INTEGRITY;
        label.Label.Sid = lowSid;
        ok = ::SetTokenInformation(lowToken, TokenIntegrityLevel, &label, sizeof(label) + ::GetLengthSid(lowSid));
        ::FreeSid(lowSid);
    }
    if (!ok) {
        RELEASE_LOG_ERROR(Process, "Couldn't make a low-integrity token for a web process (%lu)", ::GetLastError());
        ::CloseHandle(lowToken);
        return nullptr;
    }
    return lowToken;
}

// Web processes only: the network process must be able to finish its writes (cookies, storage, clearing data on
// exit) after the browser has gone, so it isn't ended with the job; the GPU process holds nothing worth limiting.
static HANDLE jobFor(ProcessLauncher::ProcessType processType)
{
    if (processType != ProcessLauncher::ProcessType::Web)
        return nullptr;
    // Kept for the browser's lifetime: closing it ends the processes in it.
    static HANDLE webJob = [] () -> HANDLE {
        HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
        if (!job)
            return nullptr;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits { };
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        JOBOBJECT_BASIC_UI_RESTRICTIONS ui { };
        ui.UIRestrictionsClass = JOB_OBJECT_UILIMIT_DESKTOP | JOB_OBJECT_UILIMIT_DISPLAYSETTINGS | JOB_OBJECT_UILIMIT_EXITWINDOWS | JOB_OBJECT_UILIMIT_SYSTEMPARAMETERS;
        if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))
            || !::SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof(ui))) {
            RELEASE_LOG_ERROR(Process, "Couldn't set up the job object for web processes: %lu", ::GetLastError());
            ::CloseHandle(job);
            return nullptr;
        }
        return job;
    }();
    return webJob;
}

static DWORD64 mitigationsFor(ProcessLauncher::ProcessType processType)
{
    DWORD64 policy = PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_REMOTE_ALWAYS_ON
        | PROCESS_CREATION_MITIGATION_POLICY_IMAGE_LOAD_NO_LOW_LABEL_ALWAYS_ON;
    if (processType == ProcessLauncher::ProcessType::Web) {
        policy |= PROCESS_CREATION_MITIGATION_POLICY_EXTENSION_POINT_DISABLE_ALWAYS_ON
            | PROCESS_CREATION_MITIGATION_POLICY_STRICT_HANDLE_CHECKS_ALWAYS_ON;
    }
    return policy;
}

// Starts the process with the launch policy above; false if Windows refused any of it (the caller then starts it the
// old way). Everything handed to UpdateProcThreadAttribute must stay alive until CreateProcess returns.
static bool createProcessWithPolicy(ProcessLauncher::ProcessType processType, wchar_t* commandLine, STARTUPINFO& startupInfo, HANDLE clientIdentifier, PROCESS_INFORMATION& processInformation)
{
    Vector<HANDLE, 4> inherited { clientIdentifier };
    if (startupInfo.dwFlags & STARTF_USESTDHANDLES) {
        for (HANDLE handle : { startupInfo.hStdInput, startupInfo.hStdOutput, startupInfo.hStdError }) {
            DWORD flags = 0;
            // The list may only hold inheritable handles, each once; others weren't inherited before either.
            if (handle && handle != INVALID_HANDLE_VALUE && ::GetHandleInformation(handle, &flags) && (flags & HANDLE_FLAG_INHERIT) && !inherited.contains(handle))
                inherited.append(handle);
        }
    }
    DWORD64 mitigations = mitigationsFor(processType);
    DWORD childPolicy = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    HANDLE job = jobFor(processType);

    const DWORD attributeCount = job ? 4 : 3;
    SIZE_T size = 0;
    ::InitializeProcThreadAttributeList(nullptr, attributeCount, 0, &size);
    Vector<uint8_t> buffer(size);
    auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(buffer.mutableSpan().data());
    if (!::InitializeProcThreadAttributeList(attributes, attributeCount, 0, &size))
        return false;

    bool ok = ::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.mutableSpan().data(), inherited.size() * sizeof(HANDLE), nullptr, nullptr)
        && ::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_MITIGATION_POLICY, &mitigations, sizeof(mitigations), nullptr, nullptr)
        && ::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, &childPolicy, sizeof(childPolicy), nullptr, nullptr)
        && (!job || ::UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job, sizeof(job), nullptr, nullptr));

    if (ok) {
        STARTUPINFOEX startupInfoEx { };
        startupInfoEx.StartupInfo = startupInfo;
        startupInfoEx.StartupInfo.cb = sizeof(startupInfoEx);
        startupInfoEx.lpAttributeList = attributes;
        // DETACHED_PROCESS: the helpers are console programs. Started from a process without a console, each would
        // get a console of its own, and Windows creates one by starting conhost.exe for the new process; the
        // child-process policy refuses that, and the helper then fails to initialize (STATUS_DLL_INIT_FAILED).
        // CREATE_NO_WINDOW is not enough: it still creates a (hidden) console. Detached, the helper has none.
        DWORD flags = EXTENDED_STARTUPINFO_PRESENT | DETACHED_PROCESS;
        bool started = false;
        if (HANDLE lowToken = lowIntegrityTokenFor(processType)) {
            started = ::CreateProcessAsUserW(lowToken, nullptr, commandLine, nullptr, nullptr, true, flags, nullptr, nullptr, &startupInfoEx.StartupInfo, &processInformation);
            if (!started)
                RELEASE_LOG_ERROR(Process, "Starting a web process at low integrity failed (%lu); starting it at the usual level", ::GetLastError());
            ::CloseHandle(lowToken);
        }
        ok = started || ::CreateProcess(nullptr, commandLine, nullptr, nullptr, true, flags, nullptr, nullptr, &startupInfoEx.StartupInfo, &processInformation);
    }
    if (!ok)
        RELEASE_LOG_ERROR(Process, "Starting a helper process with the launch policy failed (%lu); starting it without", ::GetLastError());
    ::DeleteProcThreadAttributeList(attributes);
    return ok;
}

static LPCWSTR processName(ProcessLauncher::ProcessType processType)
{
    switch (processType) {
    case ProcessLauncher::ProcessType::Web:
        return L"WebKitWebProcess.exe";
    case ProcessLauncher::ProcessType::Network:
        return L"WebKitNetworkProcess.exe";
#if ENABLE(GPU_PROCESS)
    case ProcessLauncher::ProcessType::GPU:
        return L"WebKitGPUProcess.exe";
#endif
    }
    return L"WebKitWebProcess.exe";
}

void ProcessLauncher::launchProcess()
{
    // First, create the server and client identifiers.
    HANDLE serverIdentifier, clientIdentifier;
    if (!IPC::createServerAndClientIdentifiers(serverIdentifier, clientIdentifier)) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
    }

    // Ensure that the child process inherits the client identifier.
    ::SetHandleInformation(clientIdentifier, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    // To get the full file path to WebKit2WebProcess.exe, we fild the location of WebKit2.dll,
    // remove the last path component.
    HMODULE webKitModule = ::GetModuleHandle(L"WebKit2.dll");
    ASSERT(webKitModule);
    if (!webKitModule)
        return;

    WCHAR pathStr[MAX_PATH];
    if (!::GetModuleFileName(webKitModule, pathStr, std::size(pathStr)))
        return;

    ::PathRemoveFileSpec(pathStr);
    if (!::PathAppend(pathStr, processName(m_launchOptions.processType)))
        return;

    StringBuilder commandLineBuilder;
    commandLineBuilder.append("\""_s);
    commandLineBuilder.append(String(pathStr));
    commandLineBuilder.append("\""_s);
    commandLineBuilder.append(" -type "_s);
    commandLineBuilder.append(String::number(static_cast<int>(m_launchOptions.processType)));
    commandLineBuilder.append(" -processIdentifier "_s);
    commandLineBuilder.append(String::number(m_launchOptions.processIdentifier.toUInt64()));
    commandLineBuilder.append(" -clientIdentifier "_s);
    commandLineBuilder.append(String::number(reinterpret_cast<uintptr_t>(clientIdentifier)));
    if (m_client->shouldConfigureJSCForTesting())
        commandLineBuilder.append(" -configure-jsc-for-testing"_s);
    if (!m_client->isJITEnabled())
        commandLineBuilder.append(" -disable-jit"_s);
    commandLineBuilder.append('\0');

    auto commandLine = commandLineBuilder.toString().wideCharacters();

    STARTUPINFO startupInfo { };
    startupInfo.cb = sizeof(startupInfo);
    startupInfo.dwFlags = STARTF_USESHOWWINDOW;
    startupInfo.wShowWindow = SW_HIDE;
    // Glass: when the browser itself was started with stdout/stderr redirected (diagnostics), hand the same handles
    // to the helper processes so their logs land there too. A normal launch has none, and nothing changes.
    HANDLE parentError = ::GetStdHandle(STD_ERROR_HANDLE);
    if (parentError && parentError != INVALID_HANDLE_VALUE) {
        startupInfo.dwFlags |= STARTF_USESTDHANDLES;
        startupInfo.hStdInput = ::GetStdHandle(STD_INPUT_HANDLE);
        startupInfo.hStdOutput = ::GetStdHandle(STD_OUTPUT_HANDLE);
        startupInfo.hStdError = parentError;
    }
    PROCESS_INFORMATION processInformation { };
    BOOL result = isLaunchPolicyEnabled() && createProcessWithPolicy(m_launchOptions.processType, commandLine.mutableSpan().data(), startupInfo, clientIdentifier, processInformation);
    if (!result)
        result = ::CreateProcess(0, commandLine.mutableSpan().data(), 0, 0, true, 0, 0, 0, &startupInfo, &processInformation);

    // We can now close the client identifier handle.
    ::CloseHandle(clientIdentifier);

    if (!result) {
        // FIXME: What should we do here?
        ASSERT_NOT_REACHED();
    }

    // Don't leak the thread handle.
    ::CloseHandle(processInformation.hThread);

    // We've finished launching the process, message back to the run loop.
    RefPtr<ProcessLauncher> protectedThis(this);
    m_hProcess = Win32Handle::adopt(processInformation.hProcess);
    WTF::ProcessID pid = processInformation.dwProcessId;

    RunLoop::mainSingleton().dispatch([protectedThis, pid, serverIdentifier] {
        protectedThis->didFinishLaunchingProcess(pid, IPC::Connection::Identifier { serverIdentifier });
    });
}

void ProcessLauncher::terminateProcess(const String&)
{
    if (!m_hProcess)
        return;

    ::TerminateProcess(m_hProcess.get(), 0);
}

void ProcessLauncher::platformInvalidate()
{
    m_hProcess = { };
}

} // namespace WebKit
