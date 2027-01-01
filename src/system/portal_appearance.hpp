#pragma once

#include <gio/gio.h>

#include <atomic>
#include <mutex>

namespace mpdplayer {

  // xdg-desktop-portal appearance color-scheme (1 = light, 2 = dark):
  // the cross-DE system light/dark signal (GNOME, KDE, ...). Own session
  // connection on the default main context like FolderChooser; call
  // poll() from the UI loop regularly. Degrades to NoPreference when the
  // portal is unavailable.
  // Values follow org.freedesktop.portal.Settings `color-scheme`:
  // 1 = prefer dark, 2 = prefer light (see the D-Bus interface XML).
  enum class PortalColorScheme : int {
    NoPreference = 0,
    Dark = 1,
    Light = 2,
  };

  class PortalAppearance {
  public:
    PortalAppearance();
    ~PortalAppearance();
    PortalAppearance(const PortalAppearance&) = delete;
    PortalAppearance& operator=(const PortalAppearance&) = delete;

    void start();
    void poll();

    [[nodiscard]] PortalColorScheme scheme() const {
      return static_cast<PortalColorScheme>(m_scheme.load());
    }

  private:
    static void onSettingChanged(GDBusConnection* connection, const char* senderName, const char* objectPath,
                                 const char* interfaceName, const char* signalName, GVariant* parameters,
                                 void* userData);
    void storeScheme(GVariant* valueVariant);

    std::mutex m_mutex;
    GDBusConnection* m_connection = nullptr;
    GDBusProxy* m_proxy = nullptr;
    GCancellable* m_cancellable = nullptr;
    guint m_signalId = 0;
    bool m_started = false;
    std::atomic<int> m_scheme{static_cast<int>(PortalColorScheme::NoPreference)};
  };

} // namespace mpdplayer
