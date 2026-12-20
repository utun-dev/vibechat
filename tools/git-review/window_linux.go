package main

/*
#cgo pkg-config: gtk+-3.0
#cgo LDFLAGS: -ldl
#include <gtk/gtk.h>
#include <dlfcn.h>
#include <stdlib.h>

// Системный WebKitGTK 4.1 подключаем при открытии окна. Для сборки
// достаточно заголовков GTK 3. Контекст не сохраняет данные на диск.
typedef struct _WebKitWebContext WebKitWebContext;
typedef struct _WebKitWebView WebKitWebView;
static const char *review_window(const char *title, const char *url) {
    if (!gtk_init_check(NULL, NULL)) return "GTK не удалось открыть дисплей. Запустите Git Review в графическом сеансе";
    void *lib = dlopen("libwebkit2gtk-4.1.so.0", RTLD_NOW | RTLD_LOCAL);
    if (!lib) return dlerror();
    WebKitWebContext *(*new_context)(void) = dlsym(lib, "webkit_web_context_new_ephemeral");
    GtkWidget *(*new_view)(WebKitWebContext *) = dlsym(lib, "webkit_web_view_new_with_context");
    void (*load_uri)(WebKitWebView *, const char *) = dlsym(lib, "webkit_web_view_load_uri");
    if (!new_context || !new_view || !load_uri) return "Не удалось загрузить API WebKitGTK 4.1";

    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), title);
    gtk_window_set_default_size(GTK_WINDOW(window), 1360, 860);
    gtk_window_maximize(GTK_WINDOW(window));
    WebKitWebContext *context = new_context();
    GtkWidget *view = new_view(context);
    g_object_unref(context);
    GObject *(*get_settings)(GtkWidget *) = dlsym(lib, "webkit_web_view_get_settings");
    if (get_settings) g_object_set(get_settings(view), "enable-write-console-messages-to-stdout", TRUE, NULL);
    gtk_container_add(GTK_CONTAINER(window), view);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    g_signal_connect(view, "context-menu", G_CALLBACK(gtk_true), NULL);
    load_uri((WebKitWebView *)view, url);
    gtk_widget_show_all(window);
    gtk_main();
    return NULL;
}

static void startup_error(const char *message) {
    if (!gtk_init_check(NULL, NULL)) return;
    GtkWidget *dialog = gtk_message_dialog_new(NULL, GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s", message);
    gtk_window_set_title(GTK_WINDOW(dialog), "Git Review");
    gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
}
*/
import "C"

import (
	"errors"
	"os/exec"
	"unsafe"
)

func runWindow(title, url string) error {
	t, u := C.CString(title), C.CString(url)
	defer C.free(unsafe.Pointer(t))
	defer C.free(unsafe.Pointer(u))
	if err := C.review_window(t, u); err != nil {
		return errors.New(C.GoString(err))
	}
	return nil
}

func configureGit(cmd *exec.Cmd) {}

func showStartupError(err error) {
	message := C.CString(err.Error())
	defer C.free(unsafe.Pointer(message))
	C.startup_error(message)
}
