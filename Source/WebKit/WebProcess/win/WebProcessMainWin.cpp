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
#include "WebProcessMain.h"

#include "AuxiliaryProcessMain.h"
#include "WebProcess.h"
#include "GlassCrashDumps.h"
#include <objbase.h>
#include <stdlib.h>
#include <string>

#if USE(SKIA_OPENTYPE_SVG)
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_BEGIN
#include <skia/core/SkGraphics.h>
#include <skia/modules/svg/SkSVGOpenTypeSVGDecoder.h>
WTF_IGNORE_WARNINGS_IN_THIRD_PARTY_CODE_END
#endif

namespace WebKit {
using namespace WebCore;

class WebProcessMainWin final : public AuxiliaryProcessMainBase<WebProcess> {
public:
    bool platformInitialize() override
    {
#if USE(SKIA_OPENTYPE_SVG)
        // Glyph bounds are measured here even though the GPU process paints them.
        SkGraphics::SetOpenTypeSVGDecoderFactory(SkSVGOpenTypeSVGDecoder::Make);
#endif
        return true;
    }
};

// Glass: the embedder can give web processes their own folders (a web process at low integrity can't write the usual
// ones): GLASS_WEB_TEMP for temporary files (GStreamer's media disk cache, through GLib's TEMP) and GLASS_WEB_CRASH_DIR
// for crash dumps. Applied before anything reads them; _wputenv_s sets both the C runtime's and Windows' copy.
static void useWebProcessFolders()
{
    if (const wchar_t* temp = _wgetenv(L"GLASS_WEB_TEMP"); temp && *temp) {
        std::wstring folder { temp };
        _wputenv_s(L"TEMP", folder.c_str());
        _wputenv_s(L"TMP", folder.c_str());
        _wputenv_s(L"TMPDIR", folder.c_str());
    }
    if (const wchar_t* crashes = _wgetenv(L"GLASS_WEB_CRASH_DIR"); crashes && *crashes) {
        std::wstring folder { crashes };
        _wputenv_s(L"GLASS_CRASH_DIR", folder.c_str());
    }
}

int WebProcessMain(int argc, char** argv)
{
    useWebProcessFolders();

    // WebProcess uses DirectX
    HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    RELEASE_ASSERT(SUCCEEDED(hr));
    installGlassCrashDumpWriter(L"web-process");
    return AuxiliaryProcessMain<WebProcessMainWin>(argc, argv);
}

} // namespace WebKit
