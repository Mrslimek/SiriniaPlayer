#pragma once

#include <gio/gio.h>

#include <functional>
#include <mutex>
#include <string>

namespace mpdplayer {

  // System folder picker via xdg-desktop-portal
  // (org.freedesktop.portal.FileChooser.OpenFile with directory=true)
  // instead of a hand-rolled dialog. Uses the shared session
  // connection on the default main context (the same one the MPRIS
  // thread runs); pump() must be called regularly from the UI poll
  // loop. The user callback is always delivered on the UI thread via
  // DeferredCall, with an empty path on cancel/unavailable.
  class FolderChooser {
  public:
    using Callback = std::function<void(const std::string& path)>;

    FolderChooser();
    ~FolderChooser();
    FolderChooser(const FolderChooser&) = delete;
    FolderChooser& operator=(const FolderChooser&) = delete;

    void chooseDirectory(const std::string& title, const std::string& initialDir, Callback callback);
    void chooseFile(const std::string& title, const std::string& initialDir, Callback callback);
    void pump();

  private:
    void choose(const std::string& title, const std::string& initialDir, bool directory, Callback callback);
    static void onResponse(GDBusConnection* connection, const char* senderName, const char* objectPath,
                           const char* interfaceName, const char* signalName, GVariant* parameters, void* userData);
    static void onCallDone(GObject* source, GAsyncResult* result, void* userData);
    void finish(const std::string& path);

    GDBusConnection* m_connection = nullptr;
    GDBusProxy* m_proxy = nullptr;
    GCancellable* m_cancellable = nullptr;
    std::mutex m_mutex;
    guint m_signalId = 0;
    Callback m_callback;
  };

} // namespace mpdplayer
