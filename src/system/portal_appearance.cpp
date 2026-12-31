#include "system/portal_appearance.hpp"

#include "core/log.h"

#include <utility>

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("portal-appearance");
    constexpr const char* kDesktopName = "org.freedesktop.portal.Desktop";
    constexpr const char* kDesktopPath = "/org/freedesktop/portal/desktop";
    constexpr const char* kSettingsInterface = "org.freedesktop.portal.Settings";
    constexpr const char* kAppearanceNamespace = "org.freedesktop.appearance";
    constexpr const char* kColorSchemeKey = "color-scheme";
  }

  PortalAppearance::PortalAppearance() {
    GError* error = nullptr;
    m_connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (m_connection != nullptr) {
      m_proxy = g_dbus_proxy_new_sync(m_connection, G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES, nullptr,
                                      kDesktopName, kDesktopPath, kSettingsInterface, nullptr, &error);
    }
    if (error != nullptr) {
      kLog.warn("appearance portal unavailable: {}", error->message);
      g_error_free(error);
    }
    m_cancellable = g_cancellable_new();
  }

  PortalAppearance::~PortalAppearance() {
    if (m_cancellable != nullptr) {
      g_cancellable_cancel(m_cancellable);
      g_object_unref(m_cancellable);
    }
    {
      std::scoped_lock lock(m_mutex);
      if (m_connection != nullptr && m_signalId != 0) {
        g_dbus_connection_signal_unsubscribe(m_connection, m_signalId);
        m_signalId = 0;
      }
    }
    if (m_proxy != nullptr) {
      g_object_unref(m_proxy);
    }
    if (m_connection != nullptr) {
      g_object_unref(m_connection);
    }
  }

  void PortalAppearance::start() {
    {
      std::scoped_lock lock(m_mutex);
      if (m_started || m_proxy == nullptr || m_connection == nullptr) {
        return;
      }
      m_started = true;
    }
    const guint signalId = g_dbus_connection_signal_subscribe(
        m_connection, kDesktopName, kSettingsInterface, "SettingChanged", kDesktopPath, nullptr,
        G_DBUS_SIGNAL_FLAGS_NONE, &PortalAppearance::onSettingChanged, this, nullptr);
    if (signalId == 0) {
      kLog.warn("could not subscribe to portal SettingChanged");
      return;
    }
    {
      std::scoped_lock lock(m_mutex);
      m_signalId = signalId;
    }
    GVariant* params = g_variant_new("(ss)", kAppearanceNamespace, kColorSchemeKey);
    g_dbus_proxy_call(m_proxy, "ReadOne", params, G_DBUS_CALL_FLAGS_NONE, -1, m_cancellable,
                      &PortalAppearance::onReadDone, this);
  }

  void PortalAppearance::poll() { g_main_context_iteration(nullptr, FALSE); }

  void PortalAppearance::storeScheme(GVariant* valueVariant) {
    if (valueVariant == nullptr) {
      return;
    }
    guint32 value = 0;
    if (g_variant_is_of_type(valueVariant, G_VARIANT_TYPE_UINT32)) {
      g_variant_get(valueVariant, "u", &value);
    } else {
      return;
    }
    const int scheme = value <= 2 ? static_cast<int>(value) : 0;
    m_scheme.store(scheme);
  }

  void PortalAppearance::onSettingChanged(GDBusConnection* /*connection*/, const char* /*senderName*/,
                                          const char* /*objectPath*/, const char* /*interfaceName*/,
                                          const char* /*signalName*/, GVariant* parameters, void* userData) {
    auto* self = static_cast<PortalAppearance*>(userData);
    const gchar* nameSpace = nullptr;
    const gchar* key = nullptr;
    GVariant* value = nullptr;
    g_variant_get(parameters, "(&s&s@v)", &nameSpace, &key, &value);
    if (nameSpace != nullptr && key != nullptr && value != nullptr &&
        std::string_view(nameSpace) == kAppearanceNamespace && std::string_view(key) == kColorSchemeKey) {
      self->storeScheme(value);
    }
    if (value != nullptr) {
      g_variant_unref(value);
    }
  }

  void PortalAppearance::onReadDone(GObject* source, GAsyncResult* result, void* userData) {
    auto* self = static_cast<PortalAppearance*>(userData);
    GError* error = nullptr;
    GVariant* response = g_dbus_proxy_call_finish(G_DBUS_PROXY(source), result, &error);
    if (error != nullptr) {
      kLog.warn("appearance portal ReadOne failed: {}", error->message);
      g_error_free(error);
      return;
    }
    GVariant* value = nullptr;
    g_variant_get(response, "(@v)", &value);
    self->storeScheme(value);
    if (value != nullptr) {
      g_variant_unref(value);
    }
    g_variant_unref(response);
  }

} // namespace mpdplayer
