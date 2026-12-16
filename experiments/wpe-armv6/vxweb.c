#include <stdio.h>
#include <wpe/webkit.h>
#include <wpe/fdo.h>
#include <wpe/unstable/fdo-shm.h>

static struct wpe_view_backend_exportable_fdo *surface;
static GMainLoop *loop;
static int result = 2;

static void frame(void *data, struct wpe_fdo_shm_exported_buffer *buffer) {
    wpe_view_backend_exportable_fdo_dispatch_frame_complete(surface);
    wpe_view_backend_exportable_fdo_dispatch_release_shm_exported_buffer(surface, buffer);
}

static void title(WebKitWebView *view, GParamSpec *ps, gpointer data) {
    const char *s = webkit_web_view_get_title(view);
    if (!s || !g_str_has_prefix(s, "VX ")) return;
    puts(s);
    if (g_str_has_prefix(s, "VX done ")) {
        result = g_str_has_prefix(s, "VX done widevine=available ") ? 0 : 3;
        g_main_loop_quit(loop);
    }
}

static gboolean expired(gpointer data) {
    puts("timeout waiting for the web process");
    g_main_loop_quit(loop);
    return G_SOURCE_REMOVE;
}

static void terminated(WebKitWebView *view, WebKitWebProcessTerminationReason reason, gpointer data) {
    printf("web process stopped: %d\n", reason);
    g_main_loop_quit(loop);
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    printf("WPE WebKit %u.%u.%u\n", webkit_get_major_version(), webkit_get_minor_version(), webkit_get_micro_version());
    if (argc != 2) return 64;
    gchar *html = NULL;
    if (!g_file_get_contents(argv[1], &html, NULL, NULL)) return 66;
    if (!wpe_loader_init("libWPEBackend-fdo-1.0.so.1") || !wpe_fdo_initialize_shm()) {
        puts("SHM initialization failed");
        return 2;
    }
    static const struct wpe_view_backend_exportable_fdo_client client = {.export_shm_buffer = frame};
    surface = wpe_view_backend_exportable_fdo_create(&client, NULL, 320, 180);
    if (!surface) return 2;
    struct wpe_view_backend *backend = wpe_view_backend_exportable_fdo_get_view_backend(surface);
    if (!backend) return 2;
    loop = g_main_loop_new(NULL, FALSE);
    WebKitWebView *view = webkit_web_view_new(webkit_web_view_backend_new(backend, NULL, NULL));
    if (!view) return 2;
    WebKitSettings *settings = webkit_web_view_get_settings(view);
    webkit_settings_set_enable_mediasource(settings, TRUE);
    webkit_settings_set_enable_encrypted_media(settings, TRUE);
    WebKitFeatureList *features = webkit_settings_get_all_features();
    for (gsize i = 0; i < webkit_feature_list_get_length(features); i++) {
        WebKitFeature *f = webkit_feature_list_get(features, i);
        const char *id = webkit_feature_get_identifier(f);
        if (g_strrstr(id, "EncryptedMedia") || g_strrstr(id, "MediaKey"))
            printf("feature %s=%d\n", id, webkit_settings_get_feature_enabled(settings, f));
    }
    webkit_feature_list_unref(features);
    printf("settings MSE=%d EME=%d\n", webkit_settings_get_enable_mediasource(settings),
           webkit_settings_get_enable_encrypted_media(settings));
    g_signal_connect(view, "notify::title", G_CALLBACK(title), NULL);
    g_signal_connect(view, "web-process-terminated", G_CALLBACK(terminated), NULL);
    g_timeout_add_seconds(155, expired, NULL);
    webkit_web_view_load_html(view, html, "https://localhost/");
    g_free(html);
    g_main_loop_run(loop);
    g_object_unref(view);
    g_main_loop_unref(loop);
    return result;
}
