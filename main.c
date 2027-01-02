/*
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * stackterm — a GTK4 + VTE terminal with a vertical tab toolbar.
 *
 * Each tab is an icon in a narrow strip on the left. An idle shell shows as
 * a small terminal frame with the tab's number inside; while a program runs
 * the icon shows that program (editor, ssh, top, ...). A dot marks new
 * output in background tabs.
 */
#include <sys/wait.h>
#include <gtk/gtk.h>
#include <vte/vte.h>
#include <unistd.h>
#include <math.h>

#include <stack-ui.h>

#define APP_ID "nl.davekok.StackTerm"
#ifndef VERSION
#define VERSION "0.2.5"   /* normally set by the Makefile */
#endif
#define SCROLLBACK_LINES 10000
#define ICON_SHELL "utilities-terminal-symbolic"
#define ICON_CLAUDE "st:claude"   /* drawn by tile_draw, not a theme icon */

typedef struct _StWindow StWindow;

/*
 * A tab is shared by its sidebar row and its terminal, and either may be
 * destroyed first (closing the window tears the widgets down in whatever
 * order GTK likes). Each holds one reference; when one goes away it clears
 * its pointer here, so handlers can tell the tab is half gone.
 */
typedef struct {
    StWindow    *win;
    VteTerminal *term;       /* NULL once the terminal is finalized */
    char        *command;    /* stackterm -e: what runs instead of the shell */
    GtkWidget   *row;        /* NULL once the row is finalized */
    GtkWidget   *page;       /* stack child: terminal + scrollbar */
    GtkWidget   *tile;       /* numbered frame, shown while the shell is idle */
    GtkWidget   *icon;       /* program icon, shown while a program runs */
    GtkWidget   *activity;
    const char  *icon_name;
    GPid         pid;
    gint64       quiet_until;  /* ignore output before this (startup prompt) */
    int          number;     /* shown in the tile; kept when the tab moves */
} StTab;

struct _StWindow {
    GtkApplication *app;
    GtkWindow      *window;
    GtkWidget      *sidebar;   /* stack-ui's tab bar */
    GtkWidget      *titlebar;  /* stack-ui's, with the terminal title on the left */
    GtkWidget      *title_pad; /* title bar spacer kept as wide as the sidebar */
    GtkStack       *stack;
    StTab          *hover_tab; /* tab icon under the pointer, shown in the title bar */
    guint           poll_id;
    const char     *hint;      /* hint shown in place of the terminal title (left) */
};

static StWindow *window_new(GtkApplication *app);
static void tab_new(StWindow *st, const char *cwd, char **command);

/* ------------------------------------------------------------------ */
/* Colours                                                            */

/*
 * Colours come from the Stack theme (libstacktheme when it is installed,
 * the built-in Stack Dark colours when it isn't): the CSS below uses its
 * custom properties, the terminal and the cairo drawing ask for them here.
 */

/* The terminal's palette (Tango in Stack Dark), text, background, cursor
 * and font, from the theme. Again for every terminal when it changes. */
static void apply_colors(VteTerminal *term)
{
    GdkRGBA fg = stack_ui_theme_rgba(STACK_THEME_TERM_FG);
    GdkRGBA bg = stack_ui_theme_rgba(STACK_THEME_TERM_BG);
    GdkRGBA cursor = stack_ui_theme_rgba(STACK_THEME_TERM_CURSOR);
    GdkRGBA palette[16];
    for (int i = 0; i < 16; i++)
        palette[i] = stack_ui_theme_rgba(STACK_THEME_TERM_0 + i);
    vte_terminal_set_colors(term, &fg, &bg, palette, 16);
    vte_terminal_set_color_cursor(term, &cursor);

    /* font-term: empty means VTE's default, the system monospace */
    const char *family = stack_ui_theme_font_family(STACK_THEME_FONT_TERM);
    PangoFontDescription *font = family && *family ? pango_font_description_from_string(family) : NULL;
    vte_terminal_set_font(term, font);
    if (font)
        pango_font_description_free(font);
}

/* Applies the theme again to everything that doesn't restyle through CSS:
 * the terminals and the cairo drawing areas of every window. */
static void retheme_widget(GtkWidget *w)
{
    if (VTE_IS_TERMINAL(w))
        apply_colors(VTE_TERMINAL(w));
    else if (GTK_IS_DRAWING_AREA(w))
        gtk_widget_queue_draw(w);
    for (GtkWidget *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
        retheme_widget(c);
}

static void on_theme_changed(void *data)
{
    GtkApplication *app = data;
    for (GList *l = gtk_application_get_windows(app); l; l = l->next)
        retheme_widget(GTK_WIDGET(l->data));  /* the title bar is a child too */
}

/* ------------------------------------------------------------------ */
/* Icons                                                              */

/*
 * Tab icons come from Adwaita when it is installed: it has the flat
 * "-symbolic" icons, which GTK tints with the CSS text colour. Themes such
 * as Tango lack them and would show full-colour or missing icons.
 */
static GtkIconTheme *icon_theme(void)
{
    static GtkIconTheme *theme;
    if (!theme) {
        theme = gtk_icon_theme_new();
        gtk_icon_theme_set_theme_name(theme, "Adwaita");
    }
    return theme;
}

/* Loads an icon at the image's pixel size (a paintable ignores pixel-size). */
static void set_icon(GtkWidget *image, const char *name)
{
    GtkIconTheme *theme = icon_theme();
    int size = gtk_image_get_pixel_size(GTK_IMAGE(image));
    if (!gtk_icon_theme_has_icon(theme, name)) {
        gtk_image_set_from_icon_name(GTK_IMAGE(image), name);
        return;
    }
    /* scale 2 keeps icons sharp on fractionally scaled outputs */
    GtkIconPaintable *icon = gtk_icon_theme_lookup_icon(
        theme, name, NULL, size > 0 ? size : 18, 2, GTK_TEXT_DIR_NONE, 0);
    gtk_image_set_from_paintable(GTK_IMAGE(image), GDK_PAINTABLE(icon));
    g_object_unref(icon);
}

static GtkWidget *icon_new(const char *name, int size)
{
    GtkWidget *image = gtk_image_new();
    gtk_image_set_pixel_size(GTK_IMAGE(image), size);
    set_icon(image, name);
    return image;
}

/* ------------------------------------------------------------------ */
/* Tab lifetime                                                       */

static void tab_row_gone(gpointer data)
{
    StTab *tab = data;
    tab->row = NULL;
    g_rc_box_release(tab);
}

static void tab_term_gone(gpointer data)
{
    StTab *tab = data;
    tab->term = NULL;
    g_clear_pointer(&tab->command, g_free);
    g_rc_box_release(tab);
}

/* A tab is live while its row is still in the sidebar and its terminal exists. */
static gboolean tab_live(StTab *tab)
{
    return tab && tab->row && tab->term && gtk_widget_get_parent(tab->row);
}

static StTab *current_tab(StWindow *st)
{
    StTab *tab = stack_ui_tabbar_get_current(st->sidebar);
    return tab_live(tab) ? tab : NULL;
}

/* Tabs are numbered top to bottom: the top list, then the parked tabs. */
static StTab *tab_at(StWindow *st, int idx)
{
    return stack_ui_tabbar_get_nth(st->sidebar, idx);
}

/* The tab showing number (1, 2, …), wherever it sits in the bar */
static StTab *tab_numbered(StWindow *st, int number)
{
    for (int i = 0; ; i++) {
        StTab *tab = tab_at(st, i);
        if (!tab || tab->number == number)
            return tab;
    }
}

/* A new tab's number: the lowest one no open tab shows */
static int free_number(StWindow *st)
{
    int n = 1;
    while (tab_numbered(st, n))
        n++;
    return n;
}

static void select_tab(StTab *tab)
{
    if (tab_live(tab))
        stack_ui_tabbar_select(tab->win->sidebar, tab);
}

/* ------------------------------------------------------------------ */
/* Tab info                                                           */

/* Working directory of the tab's shell, read from /proc. Caller frees. */
static char *tab_cwd(StTab *tab)
{
    if (tab->pid <= 0)
        return NULL;
    char path[64];
    g_snprintf(path, sizeof path, "/proc/%d/cwd", (int)tab->pid);
    return g_file_read_link(path, NULL);
}

static const char *tab_title(StTab *tab)
{
    const char *t = tab->term
        ? vte_terminal_get_termprop_string(tab->term, VTE_TERMPROP_XTERM_TITLE, NULL)
        : NULL;
    return (t && *t) ? t : "Terminal";
}

/*
 * Programs with a full-screen text interface get their own tab icon. Anything
 * else keeps the numbered prompt tile.
 */
static const struct { const char *icon; const char *names[12]; } icon_map[] = {
    { "accessories-text-editor-symbolic",
      { "nano", "vim", "vim.basic", "vim.tiny", "vi", "nvim", "emacs", "micro", "hx", "kak", "joe", "mcedit" } },
    { "folder-symbolic",               { "mc", "ranger", "nnn", "lf", "yazi", "vifm" } },
    { "power-profile-performance-symbolic", { "top", "htop", "btop", "atop", "nvtop" } },
    { ICON_CLAUDE,                     { "claude" } },
};

static const char *icon_for_command(const char *comm)
{
    for (gsize i = 0; i < G_N_ELEMENTS(icon_map); i++)
        for (int j = 0; icon_map[i].names[j]; j++)
            if (g_str_equal(comm, icon_map[i].names[j]))
                return icon_map[i].icon;
    return ICON_SHELL;
}

/* Icon for whatever runs in the foreground of the tab's terminal. */
static const char *tab_fg_icon(StTab *tab)
{
    VtePty *pty = vte_terminal_get_pty(tab->term);
    if (!pty || tab->pid <= 0)
        return ICON_SHELL;
    pid_t pgrp = tcgetpgrp(vte_pty_get_fd(pty));
    if (pgrp <= 0 || pgrp == tab->pid)
        return ICON_SHELL;

    char path[64], *comm = NULL;
    g_snprintf(path, sizeof path, "/proc/%d/comm", (int)pgrp);
    if (!g_file_get_contents(path, &comm, NULL, NULL))
        return ICON_SHELL;
    g_strstrip(comm);
    const char *icon = icon_for_command(comm);
    g_free(comm);
    return icon;
}

/* ------------------------------------------------------------------ */
/* Updating the UI                                                    */

static void update_window_title(StWindow *st)
{
    StTab *tab = current_tab(st);
    const char *title = tab ? tab_title(tab) : "StackTerm";
    gtk_window_set_title(st->window, title);
    /* while the pointer is on a button or tab icon, the title bar says what it is */
    StTab *shown = tab_live(st->hover_tab) ? st->hover_tab : tab;
    stack_ui_titlebar_set_title(st->titlebar,
                       st->hint ? st->hint : shown ? tab_title(shown) : title);
}

/* ------------------------------------------------------------------ */
/* Title bar hints                                                    */

/*
 * No popups: hovering a tab icon or the + shows its title or action in place
 * of the terminal title on the left. Hovering the app name or a window button
 * shows the hint on the right, next to the app name (stack-ui's title bar).
 */

static void on_hint_enter(GtkEventControllerMotion *c, double x, double y, StWindow *st)
{
    (void)x; (void)y;
    GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c));
    st->hint = g_object_get_data(G_OBJECT(w), "st-hint");
    update_window_title(st);
}

static void on_hint_leave(GtkEventControllerMotion *c, StWindow *st)
{
    GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c));
    if (st->hint == g_object_get_data(G_OBJECT(w), "st-hint")) {
        st->hint = NULL;
        update_window_title(st);
    }
}

/* text must be a string that lives as long as the widget (a literal) */
static void hint_attach(StWindow *st, GtkWidget *widget, const char *text)
{
    g_object_set_data(G_OBJECT(widget), "st-hint", (gpointer)text);
    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "enter", G_CALLBACK(on_hint_enter), st);
    g_signal_connect(motion, "leave", G_CALLBACK(on_hint_leave), st);
    gtk_widget_add_controller(widget, motion);
}

/* A tab's title changed: refresh the title bar if it shows this tab. */
static void tab_update_tooltip(StTab *tab)
{
    if (!tab->row)
        return;
    if (current_tab(tab->win) == tab || tab->win->hover_tab == tab)
        update_window_title(tab->win);
}

static void on_tab_enter(GtkEventControllerMotion *c, double x, double y, StTab *tab)
{
    (void)c; (void)x; (void)y;
    if (!tab_live(tab))
        return;
    tab->win->hover_tab = tab;
    update_window_title(tab->win);
}

static void on_tab_leave(GtkEventControllerMotion *c, StTab *tab)
{
    (void)c;
    StWindow *st = tab->win;
    if (st->hover_tab == tab) {
        st->hover_tab = NULL;
        update_window_title(st);
    }
}

/* Tab positions changed: the numbers stay, but refresh the titles. */
static void refresh_numbers(StWindow *st)
{
    for (int i = 0; ; i++) {
        StTab *tab = tab_at(st, i);
        if (!tab)
            break;
        gtk_widget_queue_draw(tab->tile);
        tab_update_tooltip(tab);
    }
}

/* as in the app icon, which doesn't follow the theme; no theme key fits */
#define PROMPT_RED (GdkRGBA){ 1.0, 0x4f / 255.0, 0x4f / 255.0, 1.0 }

/*
 * Draws a tab's tile: a small terminal frame (in the terminal background) with a red ">" prompt,
 * the tab's number and a "_" cursor, in the row's text colour (bright white
 * for the selected tab). While a program runs the frame stays and its icon
 * is laid over it instead of the prompt and number.
 */
static void tile_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
    StTab *tab = data;
    if (!tab_live(tab))
        return;
    gboolean program = gtk_widget_get_visible(tab->icon);

    GdkRGBA color;
    gtk_widget_get_color(GTK_WIDGET(area), &color);

    /* frame */
    const double fw = 24, fh = 19, r = 3.5;
    const double x = (w - fw) / 2.0, y = (h - fh) / 2.0;
    cairo_set_line_width(cr, 1.5);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + fw - r, y + r,      r, -G_PI / 2, 0);
    cairo_arc(cr, x + fw - r, y + fh - r, r, 0, G_PI / 2);
    cairo_arc(cr, x + r,      y + fh - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, x + r,      y + r,      r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    GdkRGBA bg = stack_ui_theme_rgba(STACK_THEME_TERM_BG);
    gdk_cairo_set_source_rgba(cr, &bg);
    cairo_fill_preserve(cr);
    gdk_cairo_set_source_rgba(cr, &color);
    cairo_stroke(cr);
    if (program)
        return;

    if (g_str_equal(tab->icon_name, ICON_CLAUDE)) {
        /* an eight-spoked asterisk, like the ✳ Claude Code puts in its title */
        const double cx = x + fw / 2.0, cy2 = y + fh / 2.0, rr = 5.5;
        GdkRGBA mark = stack_ui_theme_rgba(STACK_THEME_TERM_PROMPT);
        gdk_cairo_set_source_rgba(cr, &mark);
        cairo_set_line_width(cr, 2.0);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        for (int i = 0; i < 4; i++) {
            double a = i * G_PI / 4;
            cairo_move_to(cr, cx - rr * cos(a), cy2 - rr * sin(a));
            cairo_line_to(cr, cx + rr * cos(a), cy2 + rr * sin(a));
        }
        cairo_stroke(cr);
        return;
    }

    /* red ">" prompt on the left */
    gdk_cairo_set_source_rgba(cr, &PROMPT_RED);
    const double cy = y + fh / 2.0 - 1;
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, x + 4.5, cy - 3);
    cairo_line_to(cr, x + 7.5, cy);
    cairo_line_to(cr, x + 4.5, cy + 3);
    cairo_stroke(cr);

    /* cursor and number in the text colour */
    gdk_cairo_set_source_rgba(cr, &color);

    /* "_" cursor along the bottom, under the number */
    const double nx = x + 10.5, nw = fw - 14;  /* number column */
    cairo_move_to(cr, nx + 1, y + fh - 4);
    cairo_line_to(cr, nx + nw - 1, y + fh - 4);
    cairo_stroke(cr);

    if (tab->number <= 0)
        return;

    /* tab number */
    char num[8];
    g_snprintf(num, sizeof num, "%d", tab->number);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_new();
    const char *family = stack_ui_theme_font_family(STACK_THEME_FONT_UI);
    pango_font_description_set_family(font, family && *family ? family : "Sans");
    pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
    pango_font_description_set_absolute_size(font, (tab->number < 10 ? 10 : 7.5) * PANGO_SCALE);
    pango_layout_set_font_description(layout, font);
    pango_layout_set_text(layout, num, -1);
    PangoRectangle ink;
    pango_layout_get_pixel_extents(layout, &ink, NULL);
    cairo_move_to(cr, nx + (nw - ink.width) / 2.0 - ink.x,
                      y + (fh - 3 - ink.height) / 2.0 - ink.y);
    pango_cairo_show_layout(cr, layout);
    pango_font_description_free(font);
    g_object_unref(layout);
}

static gboolean poll_icons(gpointer data)
{
    StWindow *st = data;
    for (int i = 0; ; i++) {
        StTab *tab = tab_at(st, i);
        if (!tab)
            break;
        if (!tab_live(tab))
            continue;
        const char *icon = tab_fg_icon(tab);
        if (g_strcmp0(icon, tab->icon_name) != 0) {
            tab->icon_name = icon;
            gboolean themed = !g_str_equal(icon, ICON_SHELL) && !g_str_equal(icon, ICON_CLAUDE);
            if (themed)
                set_icon(tab->icon, icon);
            gtk_widget_set_visible(tab->icon, themed);
            gtk_widget_queue_draw(tab->tile);
        }
    }
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Closing and moving tabs                                            */

static void tab_close(StTab *tab)
{
    if (!tab_live(tab))
        return;
    StWindow *st = tab->win;
    if (st->hover_tab == tab)
        st->hover_tab = NULL;
    g_signal_handlers_disconnect_by_data(tab->term, tab);
    gtk_stack_remove(st->stack, tab->page);   /* drops the terminal → SIGHUP */
    /* selects the neighbour; tab may be freed after this */
    if (!stack_ui_tabbar_remove(st->sidebar, tab))
        gtk_window_destroy(st->window);
}

/* ------------------------------------------------------------------ */
/* Tab signal handlers                                                */

static void on_spawned(VteTerminal *term, GPid pid, GError *error, gpointer data)
{
    (void)data;
    if (error) {
        g_warning("failed to spawn: %s", error->message);
        char *msg = g_strdup_printf("[%s]\r\n", error->message);
        vte_terminal_feed(term, msg, -1);
        g_free(msg);
        return;
    }
    StTab *tab = g_object_get_data(G_OBJECT(term), "st-tab");
    if (tab)
        tab->pid = pid;
}

static void on_child_exited(VteTerminal *term, int status, StTab *tab)
{
    (void)term;
    /* a command that failed stays, so its message can be read */
    if (tab->command && tab_live(tab) && status != 0) {
        char *msg = WIFEXITED(status)
            ? g_strdup_printf("\r\n[%s exited with status %d]\r\n", tab->command, WEXITSTATUS(status))
            : g_strdup_printf("\r\n[%s ended by signal %d]\r\n", tab->command, WTERMSIG(status));
        vte_terminal_feed(tab->term, msg, -1);
        g_free(msg);
        return;
    }
    tab_close(tab);  /* no-op when the window itself is going away */
}

static void on_title_changed(VteTerminal *term, const char *prop, StTab *tab)
{
    (void)term; (void)prop;
    if (tab_live(tab))
        tab_update_tooltip(tab);
}

static void on_contents_changed(VteTerminal *term, StTab *tab)
{
    (void)term;
    if (tab_live(tab) && current_tab(tab->win) != tab &&
        g_get_monotonic_time() > tab->quiet_until)
        gtk_widget_set_visible(tab->activity, TRUE);
}

/*
 * Right-click pastes the clipboard (what was copied, not merely selected).
 * The gesture sits on
 * the terminal's parent, so it only sees right-clicks the terminal itself
 * leaves alone: a program that uses the mouse (mc, htop, ...) still gets them.
 */
static void on_term_right_click(GtkGestureClick *gesture, int n_press,
                                double x, double y, StTab *tab)
{
    (void)n_press; (void)x; (void)y;
    if (!tab_live(tab))
        return;
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    vte_terminal_paste_clipboard(tab->term);
    gtk_widget_grab_focus(GTK_WIDGET(tab->term));
}

/*
 * Middle-click copies the selection to the clipboard instead of pasting it.
 * This runs in the capture phase on the terminal's parent, so VTE never sees
 * the middle button (and never pastes the primary selection).
 */
static gboolean on_term_middle(GtkEventControllerLegacy *ctrl, GdkEvent *event, StTab *tab)
{
    (void)ctrl;
    GdkEventType type = gdk_event_get_event_type(event);
    if ((type != GDK_BUTTON_PRESS && type != GDK_BUTTON_RELEASE) ||
        gdk_button_event_get_button(event) != GDK_BUTTON_MIDDLE)
        return FALSE;
    if (type == GDK_BUTTON_PRESS && tab_live(tab) &&
        vte_terminal_get_has_selection(tab->term))
        vte_terminal_copy_clipboard_format(tab->term, VTE_FORMAT_TEXT);
    return TRUE;
}

/* ------------------------------------------------------------------ */
/* Creating tabs                                                      */

/* A tab in cwd running command (a NULL-terminated argv), or the user's shell */
static void tab_new(StWindow *st, const char *cwd, char **command)
{
    StTab *tab = g_rc_box_new0(StTab);
    tab->win = st;
    tab->icon_name = ICON_SHELL;
    if (command && command[0])
        tab->command = g_strdup(command[0]);
    tab->quiet_until = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;

    /* Terminal page: VteTerminal + scrollbar */
    tab->term = VTE_TERMINAL(vte_terminal_new());
    vte_terminal_set_scrollback_lines(tab->term, SCROLLBACK_LINES);
    vte_terminal_set_mouse_autohide(tab->term, TRUE);
    apply_colors(tab->term);
    gtk_widget_set_hexpand(GTK_WIDGET(tab->term), TRUE);
    gtk_widget_set_vexpand(GTK_WIDGET(tab->term), TRUE);
    g_object_set_data_full(G_OBJECT(tab->term), "st-tab",
                           g_rc_box_acquire(tab), tab_term_gone);

    GtkWidget *scrollbar = gtk_scrollbar_new(
        GTK_ORIENTATION_VERTICAL,
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(tab->term)));

    tab->page = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_append(GTK_BOX(tab->page), GTK_WIDGET(tab->term));
    gtk_box_append(GTK_BOX(tab->page), scrollbar);
    gtk_stack_add_child(st->stack, tab->page);

    GtkGesture *right = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(right), GDK_BUTTON_SECONDARY);
    g_signal_connect(right, "pressed", G_CALLBACK(on_term_right_click), tab);
    gtk_widget_add_controller(tab->page, GTK_EVENT_CONTROLLER(right));

    GtkEventController *middle = gtk_event_controller_legacy_new();
    gtk_event_controller_set_propagation_phase(middle, GTK_PHASE_CAPTURE);
    g_signal_connect(middle, "event", G_CALLBACK(on_term_middle), tab);
    gtk_widget_add_controller(tab->page, middle);

    /* Toolbar item: tile (with a program icon over it while one runs) and an activity dot */
    tab->tile = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(tab->tile), 26);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(tab->tile), 22);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(tab->tile), tile_draw, tab, NULL);
    gtk_widget_set_halign(tab->tile, GTK_ALIGN_CENTER);

    tab->icon = icon_new(ICON_SHELL, 13);
    gtk_widget_set_halign(tab->icon, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(tab->icon, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(tab->icon, "st-prog");
    gtk_widget_set_visible(tab->icon, FALSE);

    GtkWidget *face = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(face), tab->tile);
    gtk_overlay_add_overlay(GTK_OVERLAY(face), tab->icon);

    tab->activity = gtk_label_new("●");
    gtk_widget_add_css_class(tab->activity, "st-activity");
    gtk_widget_set_halign(tab->activity, GTK_ALIGN_END);
    gtk_widget_set_valign(tab->activity, GTK_ALIGN_START);
    gtk_widget_set_visible(tab->activity, FALSE);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(overlay), face);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), tab->activity);

    /* right after the current tab, in the top list */
    tab->number = free_number(st);
    tab->row = stack_ui_tabbar_insert(st->sidebar, tab, overlay, 0);
    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "enter", G_CALLBACK(on_tab_enter), tab);
    g_signal_connect(motion, "leave", G_CALLBACK(on_tab_leave), tab);
    gtk_widget_add_controller(tab->row, motion);
    g_object_set_data_full(G_OBJECT(tab->row), "st-tab", tab, tab_row_gone);

    g_signal_connect(tab->term, "child-exited", G_CALLBACK(on_child_exited), tab);
    g_signal_connect(tab->term, "termprop-changed::" VTE_TERMPROP_XTERM_TITLE,
                     G_CALLBACK(on_title_changed), tab);
    g_signal_connect(tab->term, "contents-changed",
                     G_CALLBACK(on_contents_changed), tab);

    /* Spawn the command, or the user's shell */
    char *shell = vte_get_user_shell();
    char *argv[] = { shell ? shell : (char *)"/bin/sh", NULL };
    vte_terminal_spawn_async(tab->term, VTE_PTY_DEFAULT,
                             cwd ? cwd : g_get_home_dir(),
                             command && command[0] ? command : argv, NULL, G_SPAWN_SEARCH_PATH,
                             NULL, NULL, NULL,
                             -1, NULL, on_spawned, NULL);
    g_free(shell);

    select_tab(tab);
}

static void tab_new_from_current(StWindow *st)
{
    StTab *cur = current_tab(st);
    char *cwd = cur ? tab_cwd(cur) : NULL;
    tab_new(st, cwd, NULL);
    g_free(cwd);
}

/* ------------------------------------------------------------------ */
/* Sidebar: stack-ui's tab bar                                         */

static void on_tab_selected(gpointer data, gpointer user)
{
    StTab *tab = data;
    StWindow *st = user;
    if (!tab_live(tab))
        return;
    gtk_widget_set_visible(tab->activity, FALSE);
    for (int i = 0; ; i++) {          /* the selected tile is drawn brighter */
        StTab *t = tab_at(st, i);
        if (!t)
            break;
        gtk_widget_queue_draw(t->tile);
    }
    gtk_stack_set_visible_child(st->stack, tab->page);
    update_window_title(st);
    gtk_widget_grab_focus(GTK_WIDGET(tab->term));
}

static void on_tab_close(gpointer tab, gpointer user)
{
    (void)user;
    tab_close(tab);
}

static void on_tab_add(gpointer user)
{
    tab_new_from_current(user);
}

static void on_tabs_moved(gpointer user)
{
    refresh_numbers(user);
}

/* Pins are for this window's life: a pinned tab stays at the top, and the
 * bar, the menu and Ctrl+W leave it open (its shell ending still closes
 * it). The bar has moved it already. */
static void on_tab_pinned(gpointer tab, gboolean pinned, gpointer user)
{
    (void)tab; (void)pinned; (void)user;
}

/* ------------------------------------------------------------------ */
/* Keyboard shortcuts                                                 */

#define SHORTCUT(name) \
    static gboolean name(GtkWidget *w, GVariant *args, gpointer data)
#define UNUSED (void)w; (void)args

#define BAR(data) (((StWindow *)(data))->sidebar)
SHORTCUT(sc_close_tab)
{
    UNUSED;
    StTab *tab = current_tab(data);
    if (tab && !stack_ui_tabbar_is_pinned(BAR(data), tab))
        tab_close(tab);
    return TRUE;
}
SHORTCUT(sc_next_tab)  { UNUSED; stack_ui_tabbar_select_relative(BAR(data), +1); return TRUE; }
SHORTCUT(sc_prev_tab)  { UNUSED; stack_ui_tabbar_select_relative(BAR(data), -1); return TRUE; }
SHORTCUT(sc_move_down) { UNUSED; stack_ui_tabbar_move(BAR(data), current_tab(data), +1); return TRUE; }
SHORTCUT(sc_move_up)   { UNUSED; stack_ui_tabbar_move(BAR(data), current_tab(data), -1); return TRUE; }

SHORTCUT(sc_goto_tab)
{
    (void)w;
    select_tab(tab_numbered(data, g_variant_get_int32(args) + 1));
    return TRUE;
}

SHORTCUT(sc_new_window)
{
    UNUSED;
    StWindow *st = data;
    StTab *cur = current_tab(st);
    char *cwd = cur ? tab_cwd(cur) : NULL;
    StWindow *nw = window_new(st->app);
    tab_new(nw, cwd, NULL);
    gtk_window_present(nw->window);
    g_free(cwd);
    return TRUE;
}

/*
 * Copy and paste on Ctrl+C / Ctrl+V, the usual terminal keys swapped:
 *   Ctrl+C        copy the selection; with nothing selected it reaches the
 *                 program as usual (interrupt)
 *   Ctrl+V        paste the clipboard
 *   Ctrl+Shift+C  send ^C to the program
 *   Ctrl+Shift+V  send ^V to the program
 *   Ctrl+T        new tab
 *   Ctrl+Shift+T  send ^T to the program
 */
static gboolean on_copy_paste_key(GtkEventControllerKey *ctrl, guint keyval, guint keycode,
                                  GdkModifierType state, StWindow *st)
{
    (void)ctrl; (void)keycode;
    GdkModifierType mods = state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK |
                                    GDK_ALT_MASK | GDK_SUPER_MASK);
    if (!(mods & GDK_CONTROL_MASK) || (mods & (GDK_ALT_MASK | GDK_SUPER_MASK)))
        return FALSE;
    StTab *tab = current_tab(st);
    if (!tab || !gtk_widget_has_focus(GTK_WIDGET(tab->term)))
        return FALSE;
    gboolean shift = (mods & GDK_SHIFT_MASK) != 0;

    switch (gdk_keyval_to_lower(keyval)) {
    case GDK_KEY_c:
        if (shift) {
            vte_terminal_feed_child(tab->term, "\x03", 1);
        } else {
            if (!vte_terminal_get_has_selection(tab->term))
                return FALSE;  /* let the terminal send ^C */
            vte_terminal_copy_clipboard_format(tab->term, VTE_FORMAT_TEXT);
            vte_terminal_unselect_all(tab->term);
        }
        return TRUE;
    case GDK_KEY_t:
        if (shift)
            vte_terminal_feed_child(tab->term, "\x14", 1);
        else
            tab_new_from_current(st);
        return TRUE;
    case GDK_KEY_v:
        if (shift)
            vte_terminal_feed_child(tab->term, "\x16", 1);
        else
            vte_terminal_paste_clipboard(tab->term);
        return TRUE;
    default:
        return FALSE;
    }
}

static void zoom(StWindow *st, double factor)
{
    StTab *tab = current_tab(st);
    if (!tab)
        return;
    double scale = factor == 0 ? 1.0 : vte_terminal_get_font_scale(tab->term) * factor;
    vte_terminal_set_font_scale(tab->term, CLAMP(scale, 0.25, 4.0));
}

SHORTCUT(sc_zoom_in)    { UNUSED; zoom(data, 1.1); return TRUE; }
SHORTCUT(sc_zoom_out)   { UNUSED; zoom(data, 1 / 1.1); return TRUE; }
SHORTCUT(sc_zoom_reset) { UNUSED; zoom(data, 0); return TRUE; }

SHORTCUT(sc_fullscreen)
{
    UNUSED;
    StWindow *st = data;
    if (gtk_window_is_fullscreen(st->window))
        gtk_window_unfullscreen(st->window);
    else
        gtk_window_fullscreen(st->window);
    return TRUE;
}

SHORTCUT(sc_toggle_sidebar)
{
    UNUSED;
    StWindow *st = data;
    gboolean show = !gtk_widget_get_visible(st->sidebar);
    gtk_widget_set_visible(st->sidebar, show);
    gtk_widget_set_visible(st->title_pad, show);
    StTab *tab = current_tab(st);
    if (tab)
        gtk_widget_grab_focus(GTK_WIDGET(tab->term));
    return TRUE;
}

static void add_shortcut(GtkShortcutController *ctrl, const char *accel,
                         GtkShortcutFunc func, StWindow *st, GVariant *args)
{
    GtkShortcutTrigger *trigger = gtk_shortcut_trigger_parse_string(accel);
    g_return_if_fail(trigger != NULL);
    GtkShortcut *sc = gtk_shortcut_new(trigger, gtk_callback_action_new(func, st, NULL));
    if (args)
        gtk_shortcut_set_arguments(sc, args);
    gtk_shortcut_controller_add_shortcut(ctrl, sc);
}

static void install_shortcuts(StWindow *st)
{
    GtkEventController *c = gtk_shortcut_controller_new();
    GtkShortcutController *sc = GTK_SHORTCUT_CONTROLLER(c);
    /* Capture phase so the terminal does not swallow these keys first */
    gtk_event_controller_set_propagation_phase(c, GTK_PHASE_CAPTURE);

    add_shortcut(sc, "<Control><Shift>w",         sc_close_tab, st, NULL);
    add_shortcut(sc, "<Control><Shift>n",         sc_new_window, st, NULL);
    add_shortcut(sc, "<Control>Page_Down",        sc_next_tab, st, NULL);
    add_shortcut(sc, "<Control>Page_Up",          sc_prev_tab, st, NULL);
    add_shortcut(sc, "<Control><Shift>Page_Down", sc_move_down, st, NULL);
    add_shortcut(sc, "<Control><Shift>Page_Up",   sc_move_up, st, NULL);
    add_shortcut(sc, "<Control>plus",             sc_zoom_in, st, NULL);
    add_shortcut(sc, "<Control>equal",            sc_zoom_in, st, NULL);
    add_shortcut(sc, "<Control>minus",            sc_zoom_out, st, NULL);
    add_shortcut(sc, "<Control>0",                sc_zoom_reset, st, NULL);
    add_shortcut(sc, "<Control><Shift>b",         sc_toggle_sidebar, st, NULL);
    add_shortcut(sc, "F11",                       sc_fullscreen, st, NULL);
    for (int i = 1; i <= 9; i++) {
        char accel[16];
        g_snprintf(accel, sizeof accel, "<Alt>%d", i);
        add_shortcut(sc, accel, sc_goto_tab, st, g_variant_new_int32(i - 1));
    }

    gtk_widget_add_controller(GTK_WIDGET(st->window), c);

    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_copy_paste_key), st);
    gtk_widget_add_controller(GTK_WIDGET(st->window), keys);
}

/* ------------------------------------------------------------------ */
/* Title bar                                                          */

/*
 * stackterm draws its own frame (client-side decorations) in the theme's
 * colours, so the title bar and the tab strip form one surface. The title
 * bar is stack-ui's.
 */

static void build_titlebar(StWindow *st)
{
    static char *version_info;
    if (!version_info)
        version_info = g_strdup_printf("StackTerm %s · GTK %u.%u.%u · VTE %u.%u.%u", VERSION,
                                       gtk_get_major_version(), gtk_get_minor_version(),
                                       gtk_get_micro_version(), vte_get_major_version(),
                                       vte_get_minor_version(), vte_get_micro_version());
    /* drag to move, double-click to maximize, right-click for labwc's window menu */
    st->titlebar = stack_ui_titlebar_new(st->window, "StackTerm", version_info);

    /* Terminal title on the left, lined up with the terminal text below it:
     * a spacer as wide as the sidebar, then the terminal's text padding
     * (the title's 12px margin = vte-terminal's left padding). */
    st->title_pad = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkSizeGroup *group = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    gtk_size_group_add_widget(group, st->title_pad);
    gtk_size_group_add_widget(group, st->sidebar);
    g_object_unref(group);
    stack_ui_titlebar_set_start(st->titlebar, st->title_pad);

    gtk_window_set_titlebar(st->window, st->titlebar);
}

/* ------------------------------------------------------------------ */
/* Window                                                             */

static const char *css =
    ".st-activity { font-size: var(--st-size-tiny); color: var(--st-warning); margin: 0 2px 0 0; }"
    /* our own frame in the theme's frame colour: rounded corners and a 4px
     * border around the terminal while the window floats */
    "window.csd { border-radius: 8px; }"
    "window.csd.maximized, window.csd.fullscreen, window.csd.tiled,"
    "window.csd.tiled-top, window.csd.tiled-bottom, window.csd.tiled-left,"
    "window.csd.tiled-right { border-radius: 0; }"
    ".st-body { background: var(--st-frame); }"
    "window.csd:not(.maximized):not(.fullscreen):not(.tiled) .st-body"
    "  { padding: 0 4px 4px 0; }"
    /* the terminal inset: rounded all round while the window floats; when
     * maximized or tiled only where it meets the sidebar and title bar */
    ".st-stack { border-radius: 8px; }"
    "window.maximized .st-stack, window.tiled .st-stack { border-radius: 8px 0 0 0; }"
    "window.fullscreen .st-stack { border-radius: 0; }"
    /* breathing room between the text and the edges of the terminal */
    "vte-terminal { padding: 10px 8px 6px 12px; }"
    ".st-stack, .st-stack scrollbar { background: var(--st-term-bg); }";

static void load_css(void)
{
    static gboolean loaded = FALSE;
    if (loaded)
        return;
    loaded = TRUE;
    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider, css);
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(provider),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

static void window_free(gpointer data)
{
    StWindow *st = data;
    g_source_remove(st->poll_id);
    g_free(st);
}

static StWindow *window_new(GtkApplication *app)
{
    load_css();

    StWindow *st = g_new0(StWindow, 1);
    st->app = app;
    st->window = GTK_WINDOW(gtk_application_window_new(app));
    g_object_set_data(G_OBJECT(st->window), "st-window", st);
    g_object_set_data_full(G_OBJECT(st->window), "st-window", st, window_free);
    gtk_window_set_title(st->window, "StackTerm");
    gtk_window_set_default_size(st->window, 1000, 600);
    gtk_window_maximize(st->window);  /* restoring brings back the size above */

    /* the tab bar: one icon per tab */
    static const StackUiTabBarCallbacks tab_callbacks = {
        .selected = on_tab_selected,
        .close = on_tab_close,
        .add = on_tab_add,
        .moved = on_tabs_moved,
        .pinned = on_tab_pinned,
    };
    st->sidebar = stack_ui_tabbar_new(&tab_callbacks, st);
    hint_attach(st, stack_ui_tabbar_get_add_button(st->sidebar), "New tab (Ctrl+T)");

    /* Terminal stack */
    st->stack = GTK_STACK(gtk_stack_new());
    gtk_stack_set_transition_type(st->stack, GTK_STACK_TRANSITION_TYPE_NONE);
    gtk_widget_set_hexpand(GTK_WIDGET(st->stack), TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(st->stack), "st-stack");

    gtk_widget_set_overflow(GTK_WIDGET(st->stack), GTK_OVERFLOW_HIDDEN);  /* clip to the rounded corner */

    GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(hbox, "st-body");
    gtk_box_append(GTK_BOX(hbox), st->sidebar);
    gtk_box_append(GTK_BOX(hbox), GTK_WIDGET(st->stack));

    gtk_window_set_child(st->window, hbox);
    build_titlebar(st);
    install_shortcuts(st);
    st->poll_id = g_timeout_add(750, poll_icons, st);
    return st;
}

/* ------------------------------------------------------------------ */

/*
 * Every launch, the first or a later one passed on to the first, opens a
 * window in the directory it was started in. "stackterm -e COMMAND [ARG...]"
 * runs COMMAND instead of the shell, in a new tab of the window last used;
 * main() turns the -e into "--" so GApplication leaves what follows alone.
 */
static int on_command_line(GApplication *app, GApplicationCommandLine *cl, gpointer data)
{
    (void)data;
    int argc;
    char **argv = g_application_command_line_get_arguments(cl, &argc);
    /* what GApplication's option parsing left; it drops the "--" itself
     * unless an option-like argument follows */
    char **command = argv + 1;
    if (*command && g_str_equal(*command, "--"))
        command++;
    if (!*command)
        command = NULL;
    /* a command goes in a tab of the window last used, if there is one */
    GtkWindow *active = command ? gtk_application_get_active_window(GTK_APPLICATION(app)) : NULL;
    StWindow *st = active ? g_object_get_data(G_OBJECT(active), "st-window") : NULL;
    if (!st)
        st = window_new(GTK_APPLICATION(app));
    tab_new(st, g_application_command_line_get_cwd(cl), command);
    gtk_window_present(st->window);
    g_strfreev(argv);
    return 0;
}

/* The theme's CSS goes in before our own, which refers to it. When the
 * library is in use it also picks GTK's light or dark variant. */
static void on_startup(GApplication *app, gpointer data)
{
    (void)data;
    stack_ui_theme_init(on_theme_changed, app);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (g_str_equal(argv[i], "-e") || g_str_equal(argv[i], "--")) {
            argv[i] = (char *)"--";
            break;
        }
    GtkApplication *app = gtk_application_new(APP_ID, G_APPLICATION_HANDLES_COMMAND_LINE);
    gtk_window_set_default_icon_name(APP_ID);
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(on_command_line), NULL);
    int status = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return status;
}
