/*
 * Copyright (C) 2020 Igalia S.L.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 *
 *  You should have received a copy of the GNU Lesser General Public
 *  License along with this library; if not, write to the Free Software
 *  Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

#include "config.h"
#include "UserMediaPermissionRequestManagerProxy.h"

#include "UserMediaCaptureManagerMessages.h"
#include "WebPageProxy.h"
#include "WebPreferences.h"
#include "WebProcessPool.h"
#include "WebProcessProxy.h"

#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(GPU_PROCESS)
#include "GPUProcessProxy.h"
#endif
#include <WebCore/CaptureDeviceWithCapabilities.h>
#include <WebCore/ContextDestructionObserverInlines.h>
#include <WebCore/MediaConstraintType.h>
#include <WebCore/UserMediaRequest.h>

namespace IPC {
class Decoder;
template<> struct ArgumentCoder<WebCore::RealtimeMediaSourceCenter::ValidDevices> {
    static std::optional<WebCore::RealtimeMediaSourceCenter::ValidDevices> decode(Decoder&);
};
}

namespace WebKit {
using namespace WebCore;

#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(GPU_PROCESS)
// Glass: when the GPU process opens cameras, it also lists the devices and checks constraints, so that the web process
// (which may run at low integrity and see fewer devices) has no part in it.
static RefPtr<GPUProcessProxy> gpuProcessForCapture(WebPageProxy& page)
{
    if (!page.preferences().captureVideoInGPUProcessEnabled())
        return nullptr;
    return &protect(page.legacyMainFrameProcess().processPool())->ensureGPUProcess();
}
#endif

void UserMediaPermissionRequestManagerProxy::validateUserMediaRequestConstraints(RealtimeMediaSourceCenter::ValidateHandler&& validateHandler, WebCore::MediaDeviceHashSalts&& deviceIDHashSalts)
{
#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(GPU_PROCESS)
    if (RefPtr gpuProcess = gpuProcessForCapture(*m_page)) {
        gpuProcess->validateUserMediaRequestConstraints(m_currentUserMediaRequest->userRequest(), WTF::move(deviceIDHashSalts), WTF::move(validateHandler));
        return;
    }
#endif
    protect(m_page->legacyMainFrameProcess().connection())->sendWithAsyncReply(Messages::UserMediaCaptureManager::ValidateUserMediaRequestConstraints(m_currentUserMediaRequest->userRequest(), WTF::move(deviceIDHashSalts)), WTF::move(validateHandler));
}

void UserMediaPermissionRequestManagerProxy::platformGetMediaStreamDevices(bool revealIdsAndLabels, CompletionHandler<void(Vector<CaptureDeviceWithCapabilities>&&)>&& completionHandler)
{
#if PLATFORM(WIN) && USE(GSTREAMER) && ENABLE(GPU_PROCESS)
    if (RefPtr gpuProcess = gpuProcessForCapture(*m_page)) {
        gpuProcess->getMediaStreamDevices(revealIdsAndLabels, WTF::move(completionHandler));
        return;
    }
#endif
    protect(m_page->legacyMainFrameProcess().connection())->sendWithAsyncReply(Messages::UserMediaCaptureManager::GetMediaStreamDevices(revealIdsAndLabels), WTF::move(completionHandler));
}

} // namespace WebKit
