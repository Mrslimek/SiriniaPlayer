#include "system/folder_chooser.hpp"

#include "core/deferred_call.h"
#include "core/log.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <utility>

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("folder-chooser");
  }

  FolderChooser::FolderChooser() {
    GError* error = nullptr;
    m_connection = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (m_connection != nullptr) {
      m_proxy = g_dbus_proxy_new_sync(m_connection, G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES, nullptr,
                                      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                      "org.freedesktop.portal.FileChooser", nullptr, &error);
    }
    if (error != nullptr) {
      kLog.warn("file chooser portal unavailable: {}", error->message);
      g_error_free(error);
    }
    m_cancellable = g_cancellable_new();
  }

  FolderChooser::~FolderChooser() {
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
      m_callback = nullptr;
    }
    if (m_proxy != nullptr) {
      g_object_unref(m_proxy);
    }
    if (m_connection != nullptr) {
      g_object_unref(m_connection);
    }
  }

  void FolderChooser::chooseDirectory(const std::string& title, const std::string& initialDir, Callback callback) {
    choose(title, initialDir, true, std::move(callback));
  }

  void FolderChooser::chooseFile(const std::string& title, const std::string& initialDir, Callback callback) {
    choose(title, initialDir, false, std::move(callback));
  }

  void FolderChooser::choose(const std::string& title, const std::string& initialDir, bool directory,
                             Callback callback) {
    {
      std::scoped_lock lock(m_mutex);
      if (m_callback) {
        kLog.warn("file chooser already open; ignoring new request");
        return;
      }
      m_callback = std::move(callback);
    }
    if (m_proxy == nullptr || m_connection == nullptr) {
      kLog.warn("file chooser portal unavailable");
      finish("");
      return;
    }
    static std::atomic<unsigned> counter{0};
    const std::string token =
        "sirinia" + std::to_string(static_cast<long>(::getpid())) + "_" + std::to_string(counter.fetch_add(1));
    std::string sender = g_dbus_connection_get_unique_name(m_connection);
    sender.erase(std::remove(sender.begin(), sender.end(), ':'), sender.end());
    std::ranges::replace(sender, '.', '_');
    const std::string requestPath = "/org/freedesktop/portal/desktop/request/" + sender + "/" + token;

    const guint signalId = g_dbus_connection_signal_subscribe(
        m_connection, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
        requestPath.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &FolderChooser::onResponse, this, nullptr);
    if (signalId == 0) {
      kLog.warn("could not subscribe to portal response");
      finish("");
      return;
    }
    {
      std::scoped_lock lock(m_mutex);
      m_signalId = signalId;
    }

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&options, "{sv}", "directory", g_variant_new_boolean(directory ? TRUE : FALSE));
    g_variant_builder_add(&options, "{sv}", "title", g_variant_new_string(title.c_str()));
    g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    if (!initialDir.empty()) {
      std::string folder = initialDir;
      folder.push_back('\0');
      GBytes* folderBytes = g_bytes_new(folder.data(), folder.size());
      GVariant* currentFolder = g_variant_new_from_bytes(G_VARIANT_TYPE("ay"), folderBytes, TRUE);
      g_bytes_unref(folderBytes);
      g_variant_builder_add(&options, "{sv}", "current_folder", currentFolder);
    }
    // For container types g_variant_new takes the builder itself.
    // The call consumes `params`.
    GVariant* params = g_variant_new("(ssa{sv})", "", title.c_str(), &options);
    g_dbus_proxy_call(m_proxy, "OpenFile", params, G_DBUS_CALL_FLAGS_NONE, -1, m_cancellable,
                      &FolderChooser::onCallDone, this);
  }

  void FolderChooser::pump() {
    g_main_context_iteration(nullptr, FALSE);
  }

  void FolderChooser::onCallDone(GObject* source, GAsyncResult* result, void* userData) {
    auto* self = static_cast<FolderChooser*>(userData);
    GError* error = nullptr;
    GVariant* response = g_dbus_proxy_call_finish(G_DBUS_PROXY(source), result, &error);
    if (error != nullptr) {
      kLog.warn("file chooser request failed: {}", error->message);
      g_error_free(error);
      self->finish("");
      return;
    }
    g_variant_unref(response);
    // The user's choice arrives via the Response signal (subscribed
    // before the call, at the derived request path).
  }

  void FolderChooser::onResponse(GDBusConnection* /*connection*/, const char* /*senderName*/,
                                 const char* /*objectPath*/, const char* /*interfaceName*/,
                                 const char* /*signalName*/, GVariant* parameters, void* userData) {
    auto* self = static_cast<FolderChooser*>(userData);
    guint32 code = 1;
    GVariant* results = nullptr;
    g_variant_get(parameters, "(u@a{sv})", &code, &results);
    std::string path;
    if (code == 0 && results != nullptr) {
      gchar** uris = nullptr;
      if (g_variant_lookup(results, "uris", "^as", &uris) && uris != nullptr && uris[0] != nullptr) {
        GError* error = nullptr;
        gchar* filename = g_filename_from_uri(uris[0], nullptr, &error);
        if (filename != nullptr) {
          path = filename;
          g_free(filename);
        } else if (error != nullptr) {
          kLog.warn("could not convert portal uri: {}", error->message);
          g_error_free(error);
        }
      }
      g_strfreev(uris);
    }
    if (results != nullptr) {
      g_variant_unref(results);
    }
    self->finish(path);
  }

  void FolderChooser::finish(const std::string& path) {
    Callback callback;
    guint signalId = 0;
    {
      std::scoped_lock lock(m_mutex);
      callback = std::move(m_callback);
      m_callback = nullptr;
      signalId = m_signalId;
      m_signalId = 0;
    }
    if (m_connection != nullptr && signalId != 0) {
      g_dbus_connection_signal_unsubscribe(m_connection, signalId);
    }
    if (callback) {
      // Callbacks may dispatch on the MPRIS thread; always deliver
      // the user callback on the UI thread.
      DeferredCall::callLater([callback = std::move(callback), path] { callback(path); });
    }
  }

} // namespace mpdplayer
