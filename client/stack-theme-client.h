/* stack-theme-client.h: use libstacktheme when it's installed, and the
 * built-in Stack Dark colours when it isn't. Header-only: copy this file and
 * stack-theme-defaults.h into your program; no build dependency on
 * stack-theme. Link with -ldl on older glibc.
 *
 *     static void on_theme(void *data) { gtk_widget_queue_draw(area); }
 *     ...
 *     stack_theme_client_init(on_theme, NULL);   // after gtk_init()
 *
 * The CSS custom properties (var(--st-frame), var(--st-size-body), ...)
 * are then available to every provider of the display, and stay current:
 * GTK restyles by itself when the theme changes. Call
 * stack_theme_client_color() for colours drawn outside CSS (cairo, VTE),
 * typically again in the callback.
 */
#ifndef STACK_THEME_CLIENT_H
#define STACK_THEME_CLIENT_H

#include <dlfcn.h>
#include <gtk/gtk.h>

#include "stack-theme-defaults.h"

/* The library to load; a test can name one that doesn't exist. */
#ifndef STACK_THEME_CLIENT_SONAME
#define STACK_THEME_CLIENT_SONAME "libstacktheme.so.0"
#endif

typedef struct { float r, g, b, a; } StackThemeClientColor;

static struct {
    void *lib;
    void *theme;
    unsigned n_keys, n_fonts;
    void (*changed)(void *);
    void *user;
    GtkCssProvider *fallback;
    void *(*open)(void (*)(void *, void *), void *);
    const StackThemeClientColor *(*colors)(void *);
    GtkStyleProvider *(*css_provider)(void *);
    gboolean (*prefer_dark)(void *);
    const char *(*font_family)(void *, int);
    double (*font_size)(void *, int);
    void (*dialog)(GtkWindow *);
    /* the login screen: another user's theme, in place of our own */
    void *(*load_for_user)(const char *);
    void (*close)(void *);
    const char *(*bg_image)(void *);
    int (*bg_mode)(void *);
    StackThemeClientColor (*bg_color)(void *);
    void *user_theme;
} stack_theme_client_;

/* The theme colours and backgrounds come from: a user's, else our own. */
static G_GNUC_UNUSED void *stack_theme_client_current_(void)
{
    return stack_theme_client_.user_theme ? stack_theme_client_.user_theme : stack_theme_client_.theme;
}

static G_GNUC_UNUSED void stack_theme_client_on_change_(void *theme, void *user)
{
    (void)theme;
    (void)user;
    if (stack_theme_client_.changed)
        stack_theme_client_.changed(stack_theme_client_.user);
}

/* Load the library (if installed), add the theme's CSS to the default
 * display and call changed whenever the theme changes. Returns TRUE when
 * the library is in use, FALSE when the built-in colours are. */
static G_GNUC_UNUSED gboolean stack_theme_client_init(void (*changed)(void *user), void *user)
{
    stack_theme_client_.changed = changed;
    stack_theme_client_.user = user;
    GdkDisplay *display = gdk_display_get_default();
    void *lib = dlopen(STACK_THEME_CLIENT_SONAME, RTLD_NOW | RTLD_LOCAL);
    if (lib) {
        unsigned (*n_keys)(void) = (unsigned (*)(void))dlsym(lib, "stack_theme_n_keys");
        unsigned (*n_fonts)(void) = (unsigned (*)(void))dlsym(lib, "stack_theme_n_fonts");
#define STC_SYM(field, name) *(void **)&stack_theme_client_.field = dlsym(lib, name)
        STC_SYM(open, "stack_theme_open");
        STC_SYM(colors, "stack_theme_colors");
        STC_SYM(css_provider, "stack_theme_css_provider");
        STC_SYM(prefer_dark, "stack_theme_prefer_dark");
        STC_SYM(font_family, "stack_theme_font_family");
        STC_SYM(font_size, "stack_theme_font_size");
        STC_SYM(dialog, "stack_theme_dialog_present");   /* optional */
        STC_SYM(load_for_user, "stack_theme_load_for_user");
        STC_SYM(close, "stack_theme_close");
        STC_SYM(bg_image, "stack_theme_bg_image");
        STC_SYM(bg_mode, "stack_theme_bg_mode");
        STC_SYM(bg_color, "stack_theme_bg_color");
#undef STC_SYM
        if (n_keys && n_fonts && stack_theme_client_.open && stack_theme_client_.colors &&
            stack_theme_client_.css_provider && stack_theme_client_.prefer_dark &&
            stack_theme_client_.font_family && stack_theme_client_.font_size) {
            stack_theme_client_.n_keys = n_keys();
            stack_theme_client_.n_fonts = n_fonts();
            stack_theme_client_.theme =
                stack_theme_client_.open(stack_theme_client_on_change_, NULL);
        }
        if (stack_theme_client_.theme) {
            stack_theme_client_.lib = lib;
        } else {
            dlclose(lib);
            stack_theme_client_.dialog = NULL;
        }
    }
    if (!display)
        return stack_theme_client_.lib != NULL;
    if (stack_theme_client_.lib) {
        gtk_style_context_add_provider_for_display(
            display, stack_theme_client_.css_provider(stack_theme_client_.theme),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION - 1);
        /* keys this program knows but the installed library doesn't */
        if (stack_theme_client_.n_keys >= STACK_THEME_N_KEYS)
            return TRUE;
    }
    stack_theme_client_.fallback = gtk_css_provider_new();
    gtk_css_provider_load_from_string(stack_theme_client_.fallback, stack_theme_default_css);
    gtk_style_context_add_provider_for_display(display,
        GTK_STYLE_PROVIDER(stack_theme_client_.fallback),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION - 2);
    return stack_theme_client_.lib != NULL;
}

static G_GNUC_UNUSED StackThemeClientColor stack_theme_client_color(StackThemeKey k)
{
    if (stack_theme_client_.lib && (unsigned)k < stack_theme_client_.n_keys)
        return stack_theme_client_.colors(stack_theme_client_current_())[k];
    const float *c = stack_theme_default_colors[k];
    return (StackThemeClientColor){ c[0], c[1], c[2], c[3] };
}

static G_GNUC_UNUSED GdkRGBA stack_theme_client_rgba(StackThemeKey k)
{
    StackThemeClientColor c = stack_theme_client_color(k);
    return (GdkRGBA){ c.r, c.g, c.b, c.a };
}

static G_GNUC_UNUSED const char *stack_theme_client_font_family(StackThemeFont k)
{
    if (stack_theme_client_.lib && (unsigned)k < stack_theme_client_.n_fonts)
        return stack_theme_client_.font_family(stack_theme_client_current_(), k);
    return stack_theme_default_font_is_size[k] ? NULL : stack_theme_default_fonts[k];
}

static G_GNUC_UNUSED double stack_theme_client_font_size(StackThemeFont k)
{
    if (stack_theme_client_.lib && (unsigned)k < stack_theme_client_.n_fonts)
        return stack_theme_client_.font_size(stack_theme_client_current_(), k);
    return stack_theme_default_font_is_size[k] ? g_ascii_strtod(stack_theme_default_fonts[k], NULL) : 0;
}

static G_GNUC_UNUSED gboolean stack_theme_client_prefer_dark(void)
{
    return stack_theme_client_.lib ? stack_theme_client_.prefer_dark(stack_theme_client_current_()) : TRUE;
}

/* For the login screen: show USER's default theme instead of our own, as
 * the library allows a system account to read it (see
 * stack_theme_load_for_user()); NULL goes back to our own. Not watched.
 * Returns TRUE when the user's theme is shown. Call after
 * stack_theme_client_init(); the changed callback runs when it switches. */
static G_GNUC_UNUSED gboolean stack_theme_client_use_user(const char *user)
{
    if (!stack_theme_client_.lib || !stack_theme_client_.load_for_user || !stack_theme_client_.close)
        return FALSE;
    GdkDisplay *display = gdk_display_get_default();
    void *t = user && *user ? stack_theme_client_.load_for_user(user) : NULL;
    if (!t && !stack_theme_client_.user_theme)
        return FALSE;
    void *old = stack_theme_client_.user_theme;
    if (display) {
        /* one theme provider at a time: of two at one priority, which wins isn't ours to pick */
        gtk_style_context_remove_provider_for_display(display,
            stack_theme_client_.css_provider(old ? old : stack_theme_client_.theme));
        gtk_style_context_add_provider_for_display(display,
            stack_theme_client_.css_provider(t ? t : stack_theme_client_.theme),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION - 1);
    }
    stack_theme_client_.user_theme = t;
    if (old)
        stack_theme_client_.close(old);
    if (stack_theme_client_.changed)
        stack_theme_client_.changed(stack_theme_client_.user);
    return t != NULL;
}

/* The background: image path (NULL for none), mode (0 fill, 1 fit,
 * 2 center, 3 tile, 4 stretch, 5 solid colour) and colour. Without the
 * library: no image, fill, and the default theme's colour. */
static G_GNUC_UNUSED const char *stack_theme_client_bg_image(void)
{
    return stack_theme_client_.lib && stack_theme_client_.bg_image
        ? stack_theme_client_.bg_image(stack_theme_client_current_()) : NULL;
}

static G_GNUC_UNUSED int stack_theme_client_bg_mode(void)
{
    return stack_theme_client_.lib && stack_theme_client_.bg_mode
        ? stack_theme_client_.bg_mode(stack_theme_client_current_()) : 0;
}

static G_GNUC_UNUSED StackThemeClientColor stack_theme_client_bg_color(void)
{
    if (stack_theme_client_.lib && stack_theme_client_.bg_color)
        return stack_theme_client_.bg_color(stack_theme_client_current_());
    return stack_theme_client_color(STACK_THEME_BASE);
}

/* The theme dialog, when the installed library has one. */
static G_GNUC_UNUSED gboolean stack_theme_client_has_dialog(void)
{
    return stack_theme_client_.dialog != NULL;
}

static G_GNUC_UNUSED void stack_theme_client_dialog(GtkWindow *parent)
{
    if (stack_theme_client_.dialog)
        stack_theme_client_.dialog(parent);
}

#endif
