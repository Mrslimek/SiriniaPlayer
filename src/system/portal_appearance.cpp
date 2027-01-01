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
    // Bounded synchronous initial read: the async variant's callback
    // could be lost depending on main-context ownership, leaving the
    // scheme stuck at NoPreference (dark default downstream).
    // Live changes still arrive via the SettingChanged subscription.
    GVariant* params = g_variant_new("(ss)", kAppearanceNamespace, kColorSchemeKey);
    GError* error = nullptr;
    GVariant* response = g_dbus_proxy_call_sync(m_proxy, "ReadOne", params, G_DBUS_CALL_FLAGS_NONE, 3000,
                                                m_cancellable, &error);
    g_variant_unref(params);
    if (error != nullptr) {
      kLog.warn("appearance portal ReadOne failed: {}", error->message);
      g_error_free(error);
      return;
    }
    GVariant* value = nullptr;
    g_variant_get(response, "(@v)", &value);
    storeScheme(value);
    if (value != nullptr) {
      g_variant_unref(value);
    }
    g_variant_unref(response);
  }

  void PortalAppearance::poll() { g_main_context_iteration(nullptr, FALSE); }

  void PortalAppearance::storeScheme(GVariant* valueVariant) {
    if (valueVariant == nullptr) {
      return;
    }
    // Some portal backends double-wrap the value (a variant inside
    // the (v) ReadOne/SettingChanged payload); unwrap until the
    // concrete scalar type remains. Intermediates are owned here;
    // the caller's reference is left untouched.
    GVariant* owned = nullptr;
    GVariant* current = valueVariant;
    while (g_variant_is_of_type(current, G_VARIANT_TYPE_VARIANT)) {
      GVariant* next = g_variant_get_variant(current);
      if (owned != nullptr) {
        g_variant_unref(owned);
      }
      owned = next;
      current = owned;
    }
    guint32 value = 0;
    bool parsed = false;
    if (g_variant_is_of_type(current, G_VARIANT_TYPE_UINT32)) {
      g_variant_get(current, "u", &value);
      parsed = true;
    } else if (g_variant_is_of_type(current, G_VARIANT_TYPE_INT32)) {
      gint signedValue = 0;
      g_variant_get(current, "i", &signedValue);
      parsed = signedValue >= 0;
      value = parsed ? static_cast<guint32>(signedValue) : 0;
    }
    if (owned != nullptr) {
      g_variant_unref(owned);
    }
    if (!parsed) {
      return;
    }
    const int scheme = value <= 2 ? static_cast<int>(value) : 0;
    if (scheme != m_scheme.load()) {
      kLog.info("portal color-scheme: {} ({})", value,
                scheme == 1 ? "dark" : scheme == 2 ? "light" : "no preference");
    }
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

} // namespace mpdplayer
