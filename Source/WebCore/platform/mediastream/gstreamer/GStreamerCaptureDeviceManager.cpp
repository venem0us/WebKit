/*
 * Copyright (C) 2018 Metrological Group B.V.
 * Author: Thibault Saunier <tsaunier@igalia.com>
 * Author: Alejandro G. Castro <alex@igalia.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Library General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Library General Public License for more details.
 *
 * You should have received a copy of the GNU Library General Public License
 * aint with this library; see the file COPYING.LIB.  If not, write to
 * the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include "config.h"

#if ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
#include "GStreamerCaptureDeviceManager.h"
#include "GStreamerCaptureDeviceMonitors.h"

#include "GStreamerCommon.h"
#include "GStreamerMockDeviceProvider.h"
#include <wtf/CallbackAggregator.h>
#include <wtf/MainThread.h>
#include <wtf/Threading.h>
#include <wtf/glib/GMallocString.h>
#include <wtf/glib/GSpanExtras.h>
#include <wtf/glib/GUniquePtr.h>
#include <wtf/text/MakeString.h>
#if OS(WINDOWS)
#include <windows.h>
#include <mutex>
#include <strmif.h>
#endif

namespace WebCore {

GST_DEBUG_CATEGORY(webkitGStreamerCaptureDeviceManagerDebugCategory);
#define GST_CAT_DEFAULT webkitGStreamerCaptureDeviceManagerDebugCategory

static bool audioCaptureSingletonInitialized = false;
static bool videoCaptureSingletonInitialized = false;

// PipeWire and PulseAudio devices say "is-default"; Windows' WASAPI devices say "device.default".
static bool isDefaultDevice(const GstStructure* properties)
{
    return gstStructureGet<bool>(properties, "is-default"_s).value_or(false)
        || gstStructureGet<bool>(properties, "device.default"_s).value_or(false);
}

static gint sortDevices(gconstpointer a, gconstpointer b)
{
    GstDevice* adev = GST_DEVICE(a), *bdev = GST_DEVICE(b);
    GUniquePtr<GstStructure> aprops(gst_device_get_properties(adev));
    GUniquePtr<GstStructure> bprops(gst_device_get_properties(bdev));
    auto aIsDefault = isDefaultDevice(aprops.get());
    auto bIsDefault = isDefaultDevice(bprops.get());

    if (aIsDefault == bIsDefault) {
        auto aName = GMallocString::unsafeAdoptFromUTF8(gst_device_get_display_name(adev));
        auto bName = GMallocString::unsafeAdoptFromUTF8(gst_device_get_display_name(bdev));

        auto result = compareSpans(aName.span(), bName.span());
        return is_eq(result) ? 0 : (is_lt(result) ? -1 : 1);
    }

    return aIsDefault > bIsDefault ? -1 : 1;
}

GStreamerAudioCaptureDeviceManager& GStreamerAudioCaptureDeviceManager::singleton()
{
    static NeverDestroyed<GStreamerAudioCaptureDeviceManager> manager;
    audioCaptureSingletonInitialized = true;
    return manager;
}

GStreamerVideoCaptureDeviceManager& GStreamerVideoCaptureDeviceManager::singleton()
{
    static NeverDestroyed<GStreamerVideoCaptureDeviceManager> manager;
    videoCaptureSingletonInitialized = true;
    return manager;
}

void teardownGStreamerCaptureDeviceManagers()
{
    if (audioCaptureSingletonInitialized) {
        auto& audioManager = GStreamerAudioCaptureDeviceManager::singleton();
        audioManager.teardown();
    }

    if (videoCaptureSingletonInitialized) {
        auto& videoManager = GStreamerVideoCaptureDeviceManager::singleton();
        videoManager.teardown();
    }
}

GStreamerCaptureDeviceManager::GStreamerCaptureDeviceManager()
{
    ensureGStreamerInitialized();

    static std::once_flag onceFlag;
    std::call_once(onceFlag, [] {
        GST_DEBUG_CATEGORY_INIT(webkitGStreamerCaptureDeviceManagerDebugCategory, "webkitcapturedevicemanager", 0, "WebKit Capture Device Manager");
        gst_device_provider_register(nullptr, "mock-device-provider", GST_RANK_PRIMARY, GST_TYPE_MOCK_DEVICE_PROVIDER);
    });

    RealtimeMediaSourceCenter::singleton().addDevicesChangedObserver(*this);
}

GStreamerCaptureDeviceManager::~GStreamerCaptureDeviceManager()
{
    teardown();
}

void GStreamerCaptureDeviceManager::teardown()
{
    GST_DEBUG_OBJECT(m_deviceMonitor.get(), "Tearing down");
    m_isTearingDown = true;
    stopMonitor();
    // Ending a source may destroy it, which unregisters its capturer.
    for (auto& capturer : std::exchange(m_capturers, { }))
        capturer->stopDevice(true);
    RealtimeMediaSourceCenter::singleton().removeDevicesChangedObserver(*this);
    m_devices.clear();
    m_gstreamerDevices.clear();
}

void GStreamerCaptureDeviceManager::stopMonitor()
{
    if (!m_deviceMonitor)
        return;

    GRefPtr bus = adoptGRef(gst_device_monitor_get_bus(m_deviceMonitor.get()));
    gst_bus_remove_watch(bus.get());
    m_busWatchInstalled = false;
    gst_device_monitor_stop(m_deviceMonitor.get());
    m_deviceMonitor.clear();
}

void GStreamerCaptureDeviceManager::devicesChanged()
{
    GST_INFO_OBJECT(m_deviceMonitor.get(), "RealtimeMediaSourceCenter notified devices list update, clearing our internal cache");
    stopMonitor();
    m_gstreamerDevices.clear();
    m_devices.clear();
}

void GStreamerCaptureDeviceManager::deviceWillBeRemoved(const String& persistentId)
{
    stopCapturing(persistentId);
}

void GStreamerCaptureDeviceManager::registerCapturer(RefPtr<GStreamerCapturer>&& capturer)
{
    GST_DEBUG("Registering capturer for device %s", capturer->devicePersistentId());
    m_capturers.append(WTF::move(capturer));
}

void GStreamerCaptureDeviceManager::unregisterCapturer(const GStreamerCapturer& capturer)
{
    GST_DEBUG("Un-registering capturer for device %s", capturer.devicePersistentId());
    m_capturers.removeAllMatching([&](auto& item) -> bool {
        return item.get() == &capturer;
    });
}

void GStreamerCaptureDeviceManager::stopCapturing(const String& persistentId)
{
    GST_DEBUG("Stopping capturer for device with persistent ID: %s", persistentId);
    // A copy: ending a source may destroy it, which unregisters its capturer.
    for (auto& capturer : Vector<RefPtr<GStreamerCapturer>> { m_capturers }) {
        GST_DEBUG("Checking capturer with device persistent ID: %s", capturer->devicePersistentId());
        if (capturer->devicePersistentId() != persistentId)
            continue;
        capturer->stopDevice(false);
        break;
    }
}

std::optional<GStreamerCaptureDevice> GStreamerCaptureDeviceManager::gstreamerDeviceWithUID(const String& deviceID)
{
    captureDevices();

    GST_DEBUG("Looking for device with UID %s", deviceID);
    for (auto& device : m_gstreamerDevices) {
        GST_LOG("Checking device with persistent ID: %s", device.persistentId());
        if (device.persistentId() == deviceID)
            return device;
    }
    GST_WARNING("Device not found");
    return std::nullopt;
}

const Vector<CaptureDevice>& GStreamerCaptureDeviceManager::captureDevices()
{
    if (m_devices.isEmpty() && !m_isTearingDown)
        refreshCaptureDevices();

    return m_devices;
}

const Vector<CaptureDevice>& GStreamerCaptureDeviceManager::speakerDevices()
{
    if (m_speakerDevices.isEmpty() && !m_isTearingDown)
        refreshCaptureDevices();

    return m_speakerDevices;
}

std::optional<GStreamerCaptureDevice> GStreamerCaptureDeviceManager::captureDeviceFromGstDevice(GRefPtr<GstDevice>&& device)
{
    GUniquePtr<GstStructure> properties(gst_device_get_properties(device.get()));
    auto deviceClassFromProperties = gstStructureGetString(properties.get(), "device.class"_s);
    if (deviceClassFromProperties == "monitor"_s)
        return { };

    auto types = deviceTypes();
    auto deviceClass = GMallocString::unsafeAdoptFromUTF8(gst_device_get_device_class(device.get()));
    // Device classes are '/'-separated words in no fixed order: Media Foundation cameras on Windows are
    // "Source/Video", PipeWire and V4L2 ones "Video/Source". gst_device_has_classes() ignores the order.
    CaptureDevice::DeviceType type;
    if (types.contains(CaptureDevice::DeviceType::Microphone) && gst_device_has_classes(device.get(), "Audio/Source")) {
        // WASAPI also lists every output's loopback (what the speakers play) as an Audio/Source; that isn't a
        // microphone, and handing it to a page would let it hear everything the computer plays.
        if (gstStructureGet<bool>(properties.get(), "wasapi2.device.loopback"_s).value_or(false))
            return { };
        type = CaptureDevice::DeviceType::Microphone;
    }
    else if (types.contains(CaptureDevice::DeviceType::Speaker) && gst_device_has_classes(device.get(), "Audio/Sink"))
        type = CaptureDevice::DeviceType::Speaker;
    else if (types.contains(CaptureDevice::DeviceType::Camera) && gst_device_has_classes(device.get(), "Video/Source"))
        type = CaptureDevice::DeviceType::Camera;
    else
        return { };

    // This isn't really a UID but should be good enough (libwebrtc
    // itself does that at least for pulseaudio devices).
    auto deviceName = GMallocString::unsafeAdoptFromUTF8(gst_device_get_display_name(device.get()));
    auto isDefault = isDefaultDevice(properties.get());
    auto label = makeString(isDefault ? "default: "_s : ""_s, deviceName.span());

    auto nodeName = gstStructureGetString(properties.get(), "node.name"_s);
    String identifier;
    if (nodeName.isEmpty())
        identifier = makeString(deviceName.span(), ", "_s, deviceClass.span(), ", "_s, deviceClass.span());
    else
        identifier = makeString(nodeName, ", "_s, deviceClass.span(), ", "_s, deviceClass.span());

    bool isMock = false;
    if (auto persistentId = gstStructureGetString(properties.get(), "persistent-id"_s)) {
        identifier = persistentId.span();
        isMock = true;
    }

    auto gstCaptureDevice = GStreamerCaptureDevice(WTF::move(device), identifier, type, deviceName.span());
    gstCaptureDevice.setEnabled(true);
    gstCaptureDevice.setIsDefault(isDefault);
    gstCaptureDevice.setIsMockDevice(isMock);
    return gstCaptureDevice;
}

void GStreamerCaptureDeviceManager::addDevice(GRefPtr<GstDevice>&& device)
{
    auto gstCaptureDevice = captureDeviceFromGstDevice(WTF::move(device));
    if (!gstCaptureDevice)
        return;

    GST_INFO_OBJECT(gstCaptureDevice->device(), "Registering %sdefault device %s", gstCaptureDevice->isDefault() ? "" : "non-", gstCaptureDevice->label());
    const auto type = gstCaptureDevice->type();
    m_gstreamerDevices.append(WTF::move(*gstCaptureDevice));
    if (type == CaptureDevice::DeviceType::Speaker)
        m_speakerDevices.append(m_gstreamerDevices.last());
    else
        m_devices.append(m_gstreamerDevices.last());
}

void GStreamerCaptureDeviceManager::removeDevice(GRefPtr<GstDevice>&& gstDevice)
{
    m_gstreamerDevices.removeFirstMatching([&](auto& captureDevice) -> bool {
        if (captureDevice.device() != gstDevice.get())
            return false;

        m_devices.removeFirstMatching([&](auto& device) -> bool {
            return device.persistentId() == captureDevice.persistentId();
        });
        m_speakerDevices.removeFirstMatching([&](auto& device) -> bool {
            return device.persistentId() == captureDevice.persistentId();
        });
        return true;
    });
}

void GStreamerCaptureDeviceManager::updateDevice(GRefPtr<GstDevice>&& gstDevice, GRefPtr<GstDevice>&& oldGstDevice)
{
    GUniquePtr<GstStructure> oldProperties(gst_device_get_properties(oldGstDevice.get()));
    GST_DEBUG_OBJECT(m_deviceMonitor.get(), "Old props: %" GST_PTR_FORMAT, oldProperties.get());
    auto wasDefault = isDefaultDevice(oldProperties.get());
    if (wasDefault) {
        auto oldGstCaptureDevice = captureDeviceFromGstDevice(GRefPtr(oldGstDevice));
        if (!oldGstCaptureDevice)
            return;

        for (auto& capturer : m_capturers) {
            if (capturer->devicePersistentId() == oldGstCaptureDevice->persistentId()) {
                m_defaultCapturer = capturer;
                break;
            }
        }
    }

    GUniquePtr<GstStructure> properties(gst_device_get_properties(gstDevice.get()));
    GST_DEBUG_OBJECT(m_deviceMonitor.get(), "New props: %" GST_PTR_FORMAT, properties.get());
    auto isDefault = isDefaultDevice(properties.get());
    if (isDefault && m_defaultCapturer) {
        auto gstCaptureDevice = captureDeviceFromGstDevice(GRefPtr(gstDevice));
        if (!gstCaptureDevice)
            return;

        m_defaultCapturer->setDevice(WTF::move(gstCaptureDevice));
        m_defaultCapturer = nullptr;
    }

    removeDevice(WTF::move(oldGstDevice));
    addDevice(WTF::move(gstDevice));
}

#if OS(WINDOWS)
// Glass: GStreamer's Media Foundation device provider follows its Media Foundation pass with a DirectShow pass
// that finds native DirectShow camera filters, such as the virtual cameras Meta's Quest software installs. That
// pass loads and opens each filter on a short-lived thread of its own. Right after a GPU process restart it has
// crashed the new GPU process (in RTWorkQ.dll, and in ntdll as the thread exits) with Meta's filters loaded.
// Real cameras come through Media Foundation, so the DirectShow pass gets an empty device list: this stand-in
// for the system device enumerator is registered in the multithreaded apartment, where GStreamer's DirectShow
// threads run, and COM hands it out before the real one. mfvideosrc's DirectShow fallback sees no devices too.
class EmptyDirectShowDeviceEnumerator final : public ICreateDevEnum, public IClassFactory {
public:
    // One static instance, never freed: no reference counting.
    STDMETHODIMP QueryInterface(REFIID iid, void** object) final
    {
        if (!object)
            return E_POINTER;
        if (iid == IID_IUnknown || iid == __uuidof(IClassFactory))
            *object = static_cast<IClassFactory*>(this);
        else if (iid == __uuidof(ICreateDevEnum))
            *object = static_cast<ICreateDevEnum*>(this);
        else {
            *object = nullptr;
            return E_NOINTERFACE;
        }
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() final { return 2; }
    STDMETHODIMP_(ULONG) Release() final { return 1; }

    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** object) final
    {
        if (!object)
            return E_POINTER;
        *object = nullptr;
        if (outer)
            return CLASS_E_NOAGGREGATION;
        return QueryInterface(iid, object);
    }
    STDMETHODIMP LockServer(BOOL) final { return S_OK; }

    // S_FALSE: the category is empty.
    STDMETHODIMP CreateClassEnumerator(REFCLSID, IEnumMoniker** enumerator, DWORD) final
    {
        if (!enumerator)
            return E_POINTER;
        *enumerator = nullptr;
        return S_FALSE;
    }
};

static void hideDirectShowCaptureFilters()
{
    static std::once_flag once;
    std::call_once(once, [] {
        // CLSID_SystemDeviceEnum, from uuids.h (which would need strmiids.lib).
        static constexpr CLSID systemDeviceEnum = { 0x62be5d10, 0x60eb, 0x11d0, { 0xbd, 0x3b, 0x00, 0xa0, 0xc9, 0x11, 0xce, 0x86 } };
        static EmptyDirectShowDeviceEnumerator enumerator;
        // A thread of our own joins the multithreaded apartment to register there; it never leaves, and the usage
        // count keeps the apartment, and with it the registration, for the life of the process.
        Thread::create("DirectShowHide"_s, [] {
            CO_MTA_USAGE_COOKIE usage;
            if (FAILED(CoIncrementMTAUsage(&usage)) || FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
                WTFLogAlways("Glass: could not join the multithreaded apartment; DirectShow cameras stay visible");
                return;
            }
            DWORD cookie;
            if (FAILED(CoRegisterClassObject(systemDeviceEnum, static_cast<IClassFactory*>(&enumerator), CLSCTX_INPROC_SERVER, REGCLS_MULTIPLEUSE, &cookie)))
                WTFLogAlways("Glass: could not hide DirectShow camera filters");
        })->waitForCompletion();
    });
}
#endif

// Creates and starts a monitor, then waits until its device providers have started. This can take seconds:
// on Windows, loading the Media Foundation plugin and creating its device provider (in add_filter) and
// starting WASAPI and Media Foundation took 2.3 to 3.2 s for each manager.
static GRefPtr<GstDeviceMonitor> createAndStartMonitor(OptionSet<CaptureDevice::DeviceType> types)
{
#if OS(WINDOWS)
    if (types.contains(CaptureDevice::DeviceType::Camera))
        hideDirectShowCaptureFilters();
#endif

    GRefPtr monitor = adoptGRef(gst_device_monitor_new());

    if (types.contains(CaptureDevice::DeviceType::Camera))
        gst_device_monitor_add_filter(monitor.get(), "Video/Source", nullptr);
    if (types.contains(CaptureDevice::DeviceType::Microphone)) {
        GRefPtr caps = adoptGRef(gst_caps_new_empty_simple("audio/x-raw"));
        gst_device_monitor_add_filter(monitor.get(), "Audio/Source", caps.get());
    }
    if (types.contains(CaptureDevice::DeviceType::Speaker) || types.contains(CaptureDevice::DeviceType::SystemAudio)) {
        GRefPtr caps = adoptGRef(gst_caps_new_empty_simple("audio/x-raw"));
        gst_device_monitor_add_filter(monitor.get(), "Audio/Sink", caps.get());
    }

    if (!gst_device_monitor_start(monitor.get())) {
        GST_WARNING_OBJECT(monitor.get(), "Could not start device monitor");
        return nullptr;
    }

#if GST_CHECK_VERSION(1, 28, 0)
    GRefPtr bus = adoptGRef(gst_device_monitor_get_bus(monitor.get()));
    GRefPtr message = adoptGRef(gst_bus_timed_pop_filtered(bus.get(), 5 * GST_SECOND, GST_MESSAGE_DEVICE_MONITOR_STARTED));
    if (message)
        GST_DEBUG_OBJECT(monitor.get(), "Device provider(s) successfully started");
    else
        GST_WARNING_OBJECT(monitor.get(), "Device provider(s) not started after 5 s, listing the devices found so far");
#endif
    return monitor;
}

// Doing all that on the main thread of the GPU process, once for the microphones and again for the cameras,
// made the UI process end it as unresponsive (it allows 3 s). This does it on another thread instead; the
// completion handler runs on the main thread once the devices are listed.
void GStreamerCaptureDeviceManager::startMonitorInBackground(CompletionHandler<void()>&& completionHandler)
{
    if (m_isTearingDown || m_deviceMonitor) {
        completionHandler();
        return;
    }

    m_startCompletionHandlers.append(WTF::move(completionHandler));
    if (m_isStartingInBackground)
        return;

    m_isStartingInBackground = true;
    GST_DEBUG("Starting the device monitor on another thread");
    // The managers are never destroyed, so the thread can keep a pointer to this one.
    Thread::create("GStreamer capture device start"_s, [this, types = deviceTypes()] {
        callOnMainThread([this, monitor = createAndStartMonitor(types)]() mutable {
            m_isStartingInBackground = false;
            // A caller on the main thread may have started one meanwhile; keep that one.
            if (monitor && !m_deviceMonitor && !m_isTearingDown)
                m_deviceMonitor = WTF::move(monitor);
            else if (monitor)
                gst_device_monitor_stop(monitor.get());
            if (m_deviceMonitor)
                refreshCaptureDevices();
            callStartCompletionHandlers();
        });
    })->detach();
}

void GStreamerCaptureDeviceManager::callStartCompletionHandlers()
{
    for (auto& handler : std::exchange(m_startCompletionHandlers, { }))
        handler();
}

void startGStreamerCaptureDeviceMonitors(bool audio, bool video, CompletionHandler<void()>&& completionHandler)
{
    auto callbackAggregator = CallbackAggregator::create(WTF::move(completionHandler));
    if (audio)
        GStreamerAudioCaptureDeviceManager::singleton().startMonitorInBackground([callbackAggregator] { });
    if (video)
        GStreamerVideoCaptureDeviceManager::singleton().startMonitorInBackground([callbackAggregator] { });
}

void GStreamerCaptureDeviceManager::refreshCaptureDevices()
{
    GST_DEBUG_OBJECT(m_deviceMonitor.get(), "Refreshing capture devices");
    m_devices.clear();
    m_gstreamerDevices.clear();
    m_speakerDevices.clear();
    if (m_isTearingDown)
        return;

    if (!m_deviceMonitor) {
        // This blocks the calling thread for as long as that takes (see startMonitorInBackground).
        m_deviceMonitor = createAndStartMonitor(deviceTypes());
        if (!m_deviceMonitor)
            return;
    }

    GList* devices = g_list_sort(gst_device_monitor_get_devices(m_deviceMonitor.get()), sortDevices);
    while (devices) {
        addDevice(adoptGRef(GST_DEVICE_CAST(devices->data)));
        devices = g_list_delete_link(devices, devices);
    }

    if (m_busWatchInstalled)
        return;
    m_busWatchInstalled = true;

    GRefPtr bus = adoptGRef(gst_device_monitor_get_bus(m_deviceMonitor.get()));

    // Flush out device-added messages queued during initial probe of the device providers.
    gst_bus_set_flushing(bus.get(), TRUE);
    gst_bus_set_flushing(bus.get(), FALSE);

    // Monitor the bus for future device messages.
    gst_bus_add_watch(bus.get(), reinterpret_cast<GstBusFunc>(+[](GstBus*, GstMessage* message, GStreamerCaptureDeviceManager* manager) -> gboolean {
        GRefPtr<GstDevice> device;
#ifndef GST_DISABLE_GST_DEBUG
        GMallocString name;
#endif
        switch (GST_MESSAGE_TYPE(message)) {
        case GST_MESSAGE_DEVICE_ADDED:
            gst_message_parse_device_added(message, &device.outPtr());
#ifndef GST_DISABLE_GST_DEBUG
            name = GMallocString::unsafeAdoptFromUTF8(gst_device_get_display_name(device.get()));
            GST_INFO_OBJECT(GST_MESSAGE_SRC(message), "Device added: %s", name.utf8());
#endif
            manager->addDevice(WTF::move(device));
            manager->deviceChanged();
            break;
        case GST_MESSAGE_DEVICE_REMOVED:
            gst_message_parse_device_removed(message, &device.outPtr());
#ifndef GST_DISABLE_GST_DEBUG
            name = GMallocString::unsafeAdoptFromUTF8(gst_device_get_display_name(device.get()));
            GST_INFO_OBJECT(GST_MESSAGE_SRC(message), "Device removed: %s", name.utf8());
#endif
            manager->removeDevice(WTF::move(device));
            manager->deviceChanged();
            break;
        case GST_MESSAGE_DEVICE_CHANGED: {
            GRefPtr<GstDevice> oldDevice;

            gst_message_parse_device_changed(message, &device.outPtr(), &oldDevice.outPtr());
#ifndef GST_DISABLE_GST_DEBUG
            name = GMallocString::unsafeAdoptFromUTF8(gst_device_get_display_name(device.get()));
            GST_INFO_OBJECT(GST_MESSAGE_SRC(message), "Device changed: %s", name.utf8());
#endif
            manager->updateDevice(WTF::move(device), WTF::move(oldDevice));
            break;
        }
        default:
            break;
        }
        return G_SOURCE_CONTINUE;
    }), this);
}

#undef GST_CAT_DEFAULT

} // namespace WebCore

#endif // ENABLE(MEDIA_STREAM) && USE(GSTREAMER)
