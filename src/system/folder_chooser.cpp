#include "system/folder_chooser.hpp"

#include "core/log.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <utility>

namespace mpdplayer {

  namespace {
    constexpr Logger kLog("folder-chooser");
  }

  FolderChooser::FolderChooser() : m_context(g_main_context_new()) {
    // Private connection bound to our own context (the shared session
    // connection belongs to MPRIS's default context/thread), then
    // restore the previous default.
    g_main_context_push_thread_default(m_context);
    GError* error = nullptr;
    std::string busAddress = g_getenv("DBUS_SESSION_BUS_ADDRESS") != nullptr
        ? g_getenv("DBUS_SESSION_BUS_ADDRESS")
        : std::string("unix:path=") +
            (g_getenv("XDG_RUNTIME_DIR") != nullptr ? g_getenv("XDG_RUNTIME_DIR") : "/tmp") + "/bus";
    m_connection = g_dbus_connection_new_for_address_sync(
        busAddress.c_str(),
        GDBusConnectionFlags(G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION),
        nullptr, nullptr, &error);
    if (m_connection != nullptr) {
      m_proxy = g_dbus_proxy_new_sync(m_connection, G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES, nullptr,
                                      "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
                                      "org.freedesktop.portal.FileChooser", nullptr, &error);
    }
    g_main_context_pop_thread_default(m_context);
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
    if (m_connection != nullptr && m_signalId != 0) {
      g_dbus_connection_signal_unsubscribe(m_connection, m_signalId);
    }
    if (m_proxy != nullptr) {
      g_object_unref(m_proxy);
    }
    if (m_connection != nullptr) {
      g_object_unref(m_connection);
    }
    if (m_context != nullptr) {
      g_main_context_unref(m_context);
    }
  }

  void FolderChooser::chooseDirectory(const std::string& title, const std::string& initialDir, Callback callback) {
    if (m_callback) {
      kLog.warn("file chooser already open; ignoring new request");
      return;
    }
    if (m_proxy == nullptr || m_connection == nullptr) {
      kLog.warn("file chooser portal unavailable");
      callback("");
      return;
    }
    static std::atomic<unsigned> counter{0};
    const std::string token =
        "sirinia" + std::to_string(static_cast<long>(::getpid())) + "_" + std::to_string(counter.fetch_add(1));
    m_callback = std::move(callback);

    GVariantBuilder options;
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&options, "{sv}", "directory", g_variant_new_boolean(TRUE));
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
    GVariant* params = g_variant_new("(ssa{sv})", "", title.c_str(), &options);
    // The call consumes `params`.
    g_dbus_proxy_call(m_proxy, "OpenFile", params, G_DBUS_CALL_FLAGS_NONE, -1, m_cancellable, &FolderChooser::onCallDone,
                      this);
  }

  void FolderChooser::pump() {
    if (m_context != nullptr) {
      g_main_context_iteration(m_context, FALSE);
    }
  }

  void FolderChooser::onCallDone(GObject* source, GAsyncResult* result, void* userData) {
    auto* self = static_cast<FolderChooser*>(userData);
    GError* error = nullptr;
    GVariant* response =
        g_dbus_proxy_call_finish(G_DBUS_PROXY(source), result, &error);
    if (error != nullptr) {
      kLog.warn("file chooser request failed: {}", error->message);
      g_error_free(error);
      self->finish("");
      return;
    }
    // Subscribe to the exact request object the frontend created for
    // us (its path is not reliably derivable from sender + token).
    // Subscribe before unreffing the reply: `handle` borrows its storage.
    const char* handle = nullptr;
    g_variant_get(response, "(o)", &handle);
    kLog.info("portal OpenFile reply handle='{}'", handle != nullptr ? handle : "(null)");
    if (handle == nullptr) {
      g_variant_unref(response);
      self->finish("");
      return;
    }
    self->m_signalId = g_dbus_connection_signal_subscribe(self->m_connection, "org.freedesktop.portal.Desktop",
                                                          "org.freedesktop.portal.Request", "Response", handle,
                                                          nullptr, G_DBUS_SIGNAL_FLAGS_NONE,
                                                          &FolderChooser::onResponse, self, nullptr);
    g_variant_unref(response);
    if (self->m_signalId == 0) {
      kLog.warn("could not subscribe to portal response");
      self->finish("");
    } else {
      kLog.info("subscribed to portal response id={}", self->m_signalId);
    }
    // The user's choice arrives via the Response signal.
  }

  void FolderChooser::onResponse(GDBusConnection* /*connection*/, const char* /*senderName*/,
                                 const char* /*objectPath*/, const char* /*interfaceName*/,
                                 const char* /*signalName*/, GVariant* parameters, void* userData) {
    auto* self = static_cast<FolderChooser*>(userData);
    kLog.info("portal Response signal received");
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
    if (m_connection != nullptr && m_signalId != 0) {
      g_dbus_connection_signal_unsubscribe(m_connection, m_signalId);
      m_signalId = 0;
    }
    Callback callback = std::move(m_callback);
    m_callback = nullptr;
    if (callback) {
      callback(path);
    }
  }

} // namespace mpdplayer
