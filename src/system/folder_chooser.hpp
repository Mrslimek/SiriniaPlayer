#pragma once

#include <gio/gio.h>

#include <functional>
#include <string>

namespace mpdplayer {

  // System folder picker via xdg-desktop-portal
  // (org.freedesktop.portal.FileChooser.OpenFile with directory=true)
  // instead of a hand-rolled dialog. Uses its own GMainContext
  // (MPRIS owns the default context on its thread); pump() must be
  // called regularly from the UI poll loop so the callback lands on
  // the UI thread. Callback receives the chosen absolute path, or an
  // empty string on cancel/unavailable.
  class FolderChooser {
  public:
    using Callback = std::function<void(const std::string& path)>;

    FolderChooser();
    ~FolderChooser();
    FolderChooser(const FolderChooser&) = delete;
    FolderChooser& operator=(const FolderChooser&) = delete;

    void chooseDirectory(const std::string& title, const std::string& initialDir, Callback callback);
    void pump();

  private:
    static void onResponse(GDBusConnection* connection, const char* senderName, const char* objectPath,
                           const char* interfaceName, const char* signalName, GVariant* parameters, void* userData);
    static void onCallDone(GObject* source, GAsyncResult* result, void* userData);
    void finish(const std::string& path);

    GMainContext* m_context = nullptr;
    GDBusConnection* m_connection = nullptr;
    GDBusProxy* m_proxy = nullptr;
    GCancellable* m_cancellable = nullptr;
    guint m_signalId = 0;
    Callback m_callback;
  };

} // namespace mpdplayer
