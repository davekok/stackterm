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

#include "client/stack-theme-client.h"

#define APP_ID "nl.davekok.StackTerm"
#ifndef VERSION
#define VERSION "0.2.3"   /* normally set by the Makefile */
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
} StTab;

struct _StWindow {
    GtkApplication *app;
    GtkWindow      *window;
    GtkWidget      *sidebar;
    GtkWidget      *title;     /* terminal title, left in our own title bar */
    GtkWidget      *title_pad; /* title bar spacer kept as wide as the sidebar */
    GtkWidget      *max_glyph; /* maximize button glyph, redrawn on (un)maximize */
    GtkListBox     *list;      /* tabs, top of the sidebar */
    GtkListBox     *parked;    /* tabs parked at the bottom of the sidebar */
    StTab          *current;   /* selected tab (borrowed; NULL once it closes) */
    gboolean        moving;    /* a row is being moved between or within the lists */
    GtkWidget      *sidebar_area; /* overlay over the sidebar's contents; takes drops */
    GtkWidget      *drop_line; /* shows where a dragged tab will land */
    GtkWidget      *add;       /* the + button */
    GtkStack       *stack;
    GtkWidget      *menu;      /* right-click popover */
    StTab          *menu_tab;  /* tab the popover is for (borrowed) */
    GtkWidget      *menu_top, *menu_up, *menu_down, *menu_bottom, *menu_park;
    StTab          *hover_tab; /* tab icon under the pointer, shown in the title bar */
    guint32         middle_time; /* time of the last middle-click a tab handled */
    guint           poll_id;
    gint64          state_changed_at; /* last full screen / maximized switch */
    const char     *hint;      /* hint shown in place of the terminal title (left) */
    const char     *hint_right;/* hint shown next to the app name (right) */
    GtkWidget      *hint_label;/* the right-hand hint label */
};

static StWindow *window_new(GtkApplication *app);
static GdkContentProvider *on_drag_prepare(GtkDragSource *src, double x, double y, StTab *tab);
static void on_drag_begin(GtkDragSource *src, GdkDrag *drag, StTab *tab);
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
    GdkRGBA fg = stack_theme_client_rgba(STACK_THEME_TERM_FG);
    GdkRGBA bg = stack_theme_client_rgba(STACK_THEME_TERM_BG);
    GdkRGBA cursor = stack_theme_client_rgba(STACK_THEME_TERM_CURSOR);
    GdkRGBA palette[16];
    for (int i = 0; i < 16; i++)
        palette[i] = stack_theme_client_rgba(STACK_THEME_TERM_0 + i);
    vte_terminal_set_colors(term, &fg, &bg, palette, 16);
    vte_terminal_set_color_cursor(term, &cursor);

    /* font-term: empty means VTE's default, the system monospace */
    const char *family = stack_theme_client_font_family(STACK_THEME_FONT_TERM);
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

static StTab *tab_from_row(GtkListBoxRow *row)
{
    return row ? g_object_get_data(G_OBJECT(row), "st-tab") : NULL;
}

static StTab *current_tab(StWindow *st)
{
    return tab_live(st->current) ? st->current : NULL;
}

static int box_count(GtkListBox *box)
{
    int n = 0;
    while (gtk_list_box_get_row_at_index(box, n))
        n++;
    return n;
}

static int tab_count(StWindow *st)
{
    return box_count(st->list) + box_count(st->parked);
}

/* The list a tab's row is in: the tabs at the top or the parked ones. */
static GtkListBox *tab_box(StTab *tab)
{
    return GTK_LIST_BOX(gtk_widget_get_parent(tab->row));
}

/* Tabs are numbered top to bottom: the top list, then the parked tabs. */
static StTab *tab_at(StWindow *st, int idx)
{
    int top = box_count(st->list);
    return idx < top ? tab_from_row(gtk_list_box_get_row_at_index(st->list, idx))
                     : tab_from_row(gtk_list_box_get_row_at_index(st->parked, idx - top));
}

static int tab_index(StTab *tab)
{
    StWindow *st = tab->win;
    GtkListBox *box = tab_box(tab);
    int idx = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(tab->row));
    return box == st->parked ? box_count(st->list) + idx : idx;
}

static void select_tab(StTab *tab)
{
    if (tab_live(tab))
        gtk_list_box_select_row(tab_box(tab), GTK_LIST_BOX_ROW(tab->row));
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
    gtk_label_set_text(GTK_LABEL(st->title),
                       st->hint ? st->hint : shown ? tab_title(shown) : title);
}

/* ------------------------------------------------------------------ */
/* Title bar hints                                                    */

/*
 * No popups: hovering a tab icon or the + shows its title or action in place
 * of the terminal title on the left; hovering the app name or a window button
 * shows the hint on the right, next to the app name.
 */

static void set_right_hint(StWindow *st, const char *text)
{
    st->hint_right = text;
    gtk_label_set_text(GTK_LABEL(st->hint_label), text ? text : "");
    gtk_widget_set_visible(st->hint_label, text != NULL);
}

static void on_hint_enter(GtkEventControllerMotion *c, double x, double y, StWindow *st)
{
    (void)x; (void)y;
    GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c));
    const char *text = g_object_get_data(G_OBJECT(w), "st-hint");
    if (g_object_get_data(G_OBJECT(w), "st-hint-right")) {
        set_right_hint(st, text);
    } else {
        st->hint = text;
        update_window_title(st);
    }
}

static void on_hint_leave(GtkEventControllerMotion *c, StWindow *st)
{
    GtkWidget *w = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(c));
    const char *text = g_object_get_data(G_OBJECT(w), "st-hint");
    if (g_object_get_data(G_OBJECT(w), "st-hint-right")) {
        if (st->hint_right == text)
            set_right_hint(st, NULL);
    } else if (st->hint == text) {
        st->hint = NULL;
        update_window_title(st);
    }
}

/* text must be a string that lives as long as the widget (a literal) */
static void hint_attach(StWindow *st, GtkWidget *widget, const char *text, gboolean right)
{
    g_object_set_data(G_OBJECT(widget), "st-hint", (gpointer)text);
    g_object_set_data(G_OBJECT(widget), "st-hint-right", GINT_TO_POINTER(right));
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

/* Tab positions changed: redraw the numbers and refresh the tooltips. */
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
    int idx = tab_index(tab);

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
    GdkRGBA bg = stack_theme_client_rgba(STACK_THEME_TERM_BG);
    gdk_cairo_set_source_rgba(cr, &bg);
    cairo_fill_preserve(cr);
    gdk_cairo_set_source_rgba(cr, &color);
    cairo_stroke(cr);
    if (program)
        return;

    if (g_str_equal(tab->icon_name, ICON_CLAUDE)) {
        /* an eight-spoked asterisk, like the ✳ Claude Code puts in its title */
        const double cx = x + fw / 2.0, cy2 = y + fh / 2.0, rr = 5.5;
        GdkRGBA mark = stack_theme_client_rgba(STACK_THEME_TERM_PROMPT);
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

    if (idx < 0)
        return;

    /* tab number */
    char num[8];
    g_snprintf(num, sizeof num, "%d", idx + 1);
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *font = pango_font_description_new();
    const char *family = stack_theme_client_font_family(STACK_THEME_FONT_UI);
    pango_font_description_set_family(font, family && *family ? family : "Sans");
    pango_font_description_set_weight(font, PANGO_WEIGHT_BOLD);
    pango_font_description_set_absolute_size(font, (idx < 9 ? 10 : 7.5) * PANGO_SCALE);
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

#define PLUS_SIZE 10

/* The "new tab" plus, drawn with the same stroke as the tab frames. */
static void plus_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
    (void)data;
    GdkRGBA color;
    gtk_widget_get_color(GTK_WIDGET(area), &color);
    gdk_cairo_set_source_rgba(cr, &color);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    const double cx = w / 2.0, cy = h / 2.0, r = PLUS_SIZE / 2.0 - 0.75;
    cairo_move_to(cr, cx - r, cy);
    cairo_line_to(cr, cx + r, cy);
    cairo_move_to(cr, cx, cy - r);
    cairo_line_to(cr, cx, cy + r);
    cairo_stroke(cr);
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
    GtkListBox *box = tab_box(tab);
    GtkListBox *other = box == st->list ? st->parked : st->list;
    int idx = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(tab->row));
    gboolean was_selected = current_tab(st) == tab;
    if (st->current == tab)
        st->current = NULL;

    if (st->menu_tab == tab) {
        gtk_popover_popdown(GTK_POPOVER(st->menu));
        st->menu_tab = NULL;
    }
    if (st->hover_tab == tab)
        st->hover_tab = NULL;

    g_signal_handlers_disconnect_by_data(tab->term, tab);
    gtk_stack_remove(st->stack, tab->page);   /* drops the terminal → SIGHUP */
    gtk_list_box_remove(box, tab->row);  /* tab may be freed after this */

    /* the neighbour in the same list, else the nearest tab in the other one */
    GtkListBoxRow *next = gtk_list_box_get_row_at_index(box, idx);
    if (!next && idx > 0)
        next = gtk_list_box_get_row_at_index(box, idx - 1);
    if (!next)
        next = gtk_list_box_get_row_at_index(other, other == st->list ? box_count(other) - 1 : 0);
    if (!next) {
        gtk_window_destroy(st->window);
        return;
    }
    if (was_selected || !current_tab(st))
        select_tab(tab_from_row(next));
    refresh_numbers(st);
}

/* Move a tab's row to position pos (-1: the end) of box, keeping it selected. */
static void tab_reinsert(StTab *tab, GtkListBox *box, int pos)
{
    StWindow *st = tab->win;
    gboolean was_selected = current_tab(st) == tab;
    GtkWidget *row = g_object_ref(tab->row);
    st->moving = TRUE;
    gtk_list_box_remove(tab_box(tab), row);
    gtk_list_box_insert(box, row, pos);
    st->moving = FALSE;
    if (was_selected)
        select_tab(tab);
    g_object_unref(row);
}

static void tab_move(StTab *tab, int delta)
{
    if (!tab_live(tab))
        return;
    StWindow *st = tab->win;
    GtkListBox *box = tab_box(tab);
    int target = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(tab->row)) + delta;
    if (target < 0 || target >= box_count(box))
        return;
    tab_reinsert(tab, box, target);
    refresh_numbers(st);
}

/*
 * Middle-click parks a tab at the bottom of the sidebar, below the
 * others already parked there; doing it again on a parked tab puts it back
 * at the end of the tabs at the top.
 */
static void tab_toggle_parked(StTab *tab)
{
    if (!tab_live(tab))
        return;
    StWindow *st = tab->win;
    tab_reinsert(tab, tab_box(tab) == st->list ? st->parked : st->list, -1);
    refresh_numbers(st);
}

/* ------------------------------------------------------------------ */
/* Right-click menu                                                   */

static void on_menu_close(GtkButton *b, StWindow *st)
{
    (void)b;
    StTab *tab = st->menu_tab;  /* popdown clears menu_tab */
    gtk_popover_popdown(GTK_POPOVER(st->menu));
    tab_close(tab);
}

/* Move a tab to the top (0) or bottom (-1) of its own group. */
static void tab_move_to(StTab *tab, int pos)
{
    if (!tab_live(tab))
        return;
    tab_reinsert(tab, tab_box(tab), pos);
    refresh_numbers(tab->win);
}

static void on_menu_top(GtkButton *b, StWindow *st)
{
    (void)b;
    StTab *tab = st->menu_tab;  /* popdown clears menu_tab */
    gtk_popover_popdown(GTK_POPOVER(st->menu));
    tab_move_to(tab, 0);
}

static void on_menu_bottom(GtkButton *b, StWindow *st)
{
    (void)b;
    StTab *tab = st->menu_tab;  /* popdown clears menu_tab */
    gtk_popover_popdown(GTK_POPOVER(st->menu));
    tab_move_to(tab, -1);
}

static void on_menu_park(GtkButton *b, StWindow *st)
{
    (void)b;
    StTab *tab = st->menu_tab;  /* popdown clears menu_tab */
    gtk_popover_popdown(GTK_POPOVER(st->menu));
    tab_toggle_parked(tab);
}

static void on_menu_up(GtkButton *b, StWindow *st)
{
    (void)b;
    StTab *tab = st->menu_tab;  /* popdown clears menu_tab */
    gtk_popover_popdown(GTK_POPOVER(st->menu));
    tab_move(tab, -1);
}

static void on_menu_down(GtkButton *b, StWindow *st)
{
    (void)b;
    StTab *tab = st->menu_tab;  /* popdown clears menu_tab */
    gtk_popover_popdown(GTK_POPOVER(st->menu));
    tab_move(tab, +1);
}

static void on_menu_closed(GtkPopover *popover, StWindow *st)
{
    (void)popover;
    st->menu_tab = NULL;
    StTab *tab = current_tab(st);
    if (tab)
        gtk_widget_grab_focus(GTK_WIDGET(tab->term));
}

static GtkWidget *menu_item(const char *label, GCallback cb, StWindow *st)
{
    GtkWidget *b = gtk_button_new_with_label(label);
    gtk_widget_add_css_class(b, "flat");
    gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(b))), 0.0f);
    g_signal_connect(b, "clicked", cb, st);
    return b;
}

static void build_menu(StWindow *st)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    st->menu_top    = menu_item("Move to top", G_CALLBACK(on_menu_top), st);
    st->menu_up     = menu_item("Move up", G_CALLBACK(on_menu_up), st);
    st->menu_down   = menu_item("Move down", G_CALLBACK(on_menu_down), st);
    st->menu_bottom = menu_item("Move to bottom", G_CALLBACK(on_menu_bottom), st);
    st->menu_park   = menu_item("Park", G_CALLBACK(on_menu_park), st);
    gtk_box_append(GTK_BOX(box), st->menu_top);
    gtk_box_append(GTK_BOX(box), st->menu_up);
    gtk_box_append(GTK_BOX(box), st->menu_down);
    gtk_box_append(GTK_BOX(box), st->menu_bottom);
    gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(box), st->menu_park);
    gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
    gtk_box_append(GTK_BOX(box), menu_item("Close tab", G_CALLBACK(on_menu_close), st));

    st->menu = gtk_popover_new();
    gtk_popover_set_child(GTK_POPOVER(st->menu), box);
    gtk_popover_set_has_arrow(GTK_POPOVER(st->menu), FALSE);
    gtk_popover_set_position(GTK_POPOVER(st->menu), GTK_POS_RIGHT);
    gtk_widget_set_parent(st->menu, st->sidebar);  /* GtkBox unparents it on dispose */
    g_signal_connect(st->menu, "closed", G_CALLBACK(on_menu_closed), st);
}

static void show_menu(StTab *tab)
{
    StWindow *st = tab->win;
    graphene_rect_t bounds;
    if (!gtk_widget_compute_bounds(tab->row, st->sidebar, &bounds))
        return;
    GdkRectangle r = {
        (int)bounds.origin.x, (int)bounds.origin.y,
        (int)bounds.size.width, (int)bounds.size.height,
    };
    st->menu_tab = tab;

    /* only offer the moves that do something, within the tab's own group */
    GtkListBox *box = tab_box(tab);
    int idx = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(tab->row));
    int last = box_count(box) - 1;
    gtk_widget_set_sensitive(st->menu_top, idx > 0);
    gtk_widget_set_sensitive(st->menu_up, idx > 0);
    gtk_widget_set_sensitive(st->menu_down, idx < last);
    gtk_widget_set_sensitive(st->menu_bottom, idx < last);
    gtk_button_set_label(GTK_BUTTON(st->menu_park),
                         box == st->parked ? "Unpark" : "Park");
    gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(st->menu_park))), 0.0f);

    gtk_popover_set_pointing_to(GTK_POPOVER(st->menu), &r);
    gtk_popover_popup(GTK_POPOVER(st->menu));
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

static void on_row_click(GtkGestureClick *gesture, int n_press,
                         double x, double y, StTab *tab)
{
    (void)n_press; (void)x; (void)y;
    guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gesture));
    if (button == GDK_BUTTON_MIDDLE && tab_live(tab)) {
        /* tell the sidebar's own middle-click handler to leave this one alone */
        tab->win->middle_time =
            gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(gesture));
        GdkModifierType mods =
            gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
        if (mods & GDK_SHIFT_MASK)
            tab_close(tab);
        else
            tab_toggle_parked(tab);
    }
    else if (button == GDK_BUTTON_SECONDARY && tab_live(tab))
        show_menu(tab);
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

    tab->row = gtk_list_box_row_new();
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(tab->row), overlay);
    gtk_widget_set_focusable(tab->row, FALSE);
    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "enter", G_CALLBACK(on_tab_enter), tab);
    g_signal_connect(motion, "leave", G_CALLBACK(on_tab_leave), tab);
    gtk_widget_add_controller(tab->row, motion);
    g_object_set_data_full(G_OBJECT(tab->row), "st-tab", tab, tab_row_gone);

    GtkDragSource *drag = gtk_drag_source_new();
    gtk_drag_source_set_actions(drag, GDK_ACTION_MOVE);
    g_signal_connect(drag, "prepare", G_CALLBACK(on_drag_prepare), tab);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_drag_begin), tab);
    gtk_widget_add_controller(tab->row, GTK_EVENT_CONTROLLER(drag));

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);  /* any button */
    g_signal_connect(click, "pressed", G_CALLBACK(on_row_click), tab);
    gtk_widget_add_controller(tab->row, GTK_EVENT_CONTROLLER(click));

    /* Insert right after the current tab; new tabs always go in the top list */
    StTab *cur = current_tab(st);
    int pos = cur && tab_box(cur) == st->list
            ? gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(cur->row)) + 1 : -1;
    gtk_list_box_insert(st->list, tab->row, pos);
    refresh_numbers(st);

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
/* Sidebar                                                            */

/* ------------------------------------------------------------------ */
/* Dragging tab icons                                                 */

/*
 * A tab icon can be dragged to a new place: between other icons in either
 * group, or into the empty space at the bottom to park it. The drag starts
 * only after the pointer has moved a few pixels, so clicks work as before.
 */

static GdkContentProvider *on_drag_prepare(GtkDragSource *src, double x, double y, StTab *tab)
{
    (void)src; (void)x; (void)y;
    if (!tab_live(tab))
        return NULL;
    return gdk_content_provider_new_typed(GTK_TYPE_LIST_BOX_ROW, tab->row);
}

static void on_drag_begin(GtkDragSource *src, GdkDrag *drag, StTab *tab)
{
    (void)drag;
    if (!tab_live(tab))
        return;
    GdkPaintable *icon = gtk_widget_paintable_new(tab->tile);
    graphene_rect_t b;
    int hx = 13, hy = 11;
    if (gtk_widget_compute_bounds(tab->tile, tab->tile, &b)) {
        hx = (int)(b.size.width / 2);
        hy = (int)(b.size.height / 2);
    }
    gtk_drag_source_set_icon(src, icon, hx, hy);
    g_object_unref(icon);
}

/*
 * Where a drop at (x, y) in the sidebar area would put a tab: the list and
 * position, and the y of the line that shows it.
 */
static void drop_spot(StWindow *st, double x, double y,
                      GtkListBox **box, int *pos, double *line_y)
{
    GtkWidget *area = st->sidebar_area;
    graphene_rect_t b;
    GtkWidget *hit = gtk_widget_pick(area, x, y, GTK_PICK_DEFAULT);
    GtkWidget *row = hit ? gtk_widget_get_ancestor(hit, GTK_TYPE_LIST_BOX_ROW) : NULL;
    if (row && gtk_widget_compute_bounds(row, area, &b)) {
        gboolean after = y > b.origin.y + b.size.height / 2;
        *box = GTK_LIST_BOX(gtk_widget_get_parent(row));
        *pos = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(row)) + (after ? 1 : 0);
        *line_y = after ? b.origin.y + b.size.height + 1 : b.origin.y - 3;
        return;
    }

    /* not over an icon: at or above the + it goes to the end of the top list, */
    double add_bottom = 0;
    if (gtk_widget_compute_bounds(st->add, area, &b))
        add_bottom = b.origin.y + b.size.height;
    if (y <= add_bottom) {
        int n = box_count(st->list);
        *box = st->list;
        *pos = -1;
        *line_y = b.origin.y - 1;
        GtkListBoxRow *last = n ? gtk_list_box_get_row_at_index(st->list, n - 1) : NULL;
        if (last && gtk_widget_compute_bounds(GTK_WIDGET(last), area, &b))
            *line_y = b.origin.y + b.size.height + 1;
        return;
    }
    /* below it, it is parked: above the parked tabs, or after the last one */
    *box = st->parked;
    int n = box_count(st->parked);
    GtkListBoxRow *first = n ? gtk_list_box_get_row_at_index(st->parked, 0) : NULL;
    if (first && gtk_widget_compute_bounds(GTK_WIDGET(first), area, &b) &&
        y < b.origin.y) {
        *pos = 0;
        *line_y = b.origin.y - 3;
        return;
    }
    *pos = -1;
    GtkListBoxRow *last = n ? gtk_list_box_get_row_at_index(st->parked, n - 1) : NULL;
    if (last && gtk_widget_compute_bounds(GTK_WIDGET(last), area, &b))
        *line_y = b.origin.y + b.size.height + 1;
    else
        *line_y = gtk_widget_get_height(area) - 6;
}

static void drop_line_hide(StWindow *st)
{
    gtk_widget_set_visible(st->drop_line, FALSE);
}

static GdkDragAction on_drop_motion(GtkDropTarget *target, double x, double y, StWindow *st)
{
    (void)target;
    GtkListBox *box;
    int pos;
    double line_y;
    drop_spot(st, x, y, &box, &pos, &line_y);
    gtk_widget_set_margin_top(st->drop_line, MAX(0, (int)line_y));
    gtk_widget_set_visible(st->drop_line, TRUE);
    return GDK_ACTION_MOVE;
}

static void on_drop_leave(GtkDropTarget *target, StWindow *st)
{
    (void)target;
    drop_line_hide(st);
}

static gboolean on_drop(GtkDropTarget *target, const GValue *value,
                        double x, double y, StWindow *st)
{
    (void)target;
    drop_line_hide(st);
    GtkWidget *row = g_value_get_object(value);
    StTab *tab = row ? tab_from_row(GTK_LIST_BOX_ROW(row)) : NULL;
    if (!tab_live(tab) || tab->win != st)
        return FALSE;

    GtkListBox *box;
    int pos;
    double line_y;
    drop_spot(st, x, y, &box, &pos, &line_y);
    /* positions count the dragged row itself while it is still in place */
    if (box == tab_box(tab) && pos != -1) {
        int idx = gtk_list_box_row_get_index(GTK_LIST_BOX_ROW(tab->row));
        if (pos > idx)
            pos--;
        if (pos == idx)
            return TRUE;
    }
    tab_reinsert(tab, box, pos);
    refresh_numbers(st);
    return TRUE;
}

/*
 * The two lists share one selection: selecting a tab in one clears the other.
 */
static void on_row_selected(GtkListBox *list, GtkListBoxRow *row, StWindow *st)
{
    StTab *tab = tab_from_row(row);
    if (!tab_live(tab)) {
        /* the selected tab was clicked away (Ctrl+click): select it again */
        if (!row && !st->moving && st->current && tab_live(st->current) &&
            tab_box(st->current) == list)
            gtk_list_box_select_row(list, GTK_LIST_BOX_ROW(st->current->row));
        return;
    }
    st->current = tab;
    gtk_list_box_unselect_all(list == st->list ? st->parked : st->list);
    gtk_widget_set_visible(tab->activity, FALSE);
    for (int i = 0; ; i++) {
        StTab *t = tab_at(st, i);
        if (!t)
            break;
        gtk_widget_queue_draw(t->tile);
    }
    gtk_stack_set_visible_child(st->stack, tab->page);
    update_window_title(st);
    gtk_widget_grab_focus(GTK_WIDGET(tab->term));
}

static void on_add_clicked(GtkButton *button, StWindow *st)
{
    (void)button;
    tab_new_from_current(st);
}

/* Middle-click on the sidebar outside the tab icons opens a new tab. */
static void on_sidebar_middle(GtkGestureClick *gesture, int n_press,
                              double x, double y, StWindow *st)
{
    (void)n_press;
    guint32 t = gtk_event_controller_get_current_event_time(GTK_EVENT_CONTROLLER(gesture));
    if (t != 0 && t == st->middle_time)
        return;  /* a tab icon got this click and closed its tab */
    GtkWidget *hit = gtk_widget_pick(st->sidebar, x, y, GTK_PICK_DEFAULT);
    if (hit && gtk_widget_get_ancestor(hit, GTK_TYPE_LIST_BOX_ROW))
        return;
    tab_new_from_current(st);
}

static void select_index(StWindow *st, int idx)
{
    select_tab(tab_at(st, idx));
}

static void select_relative(StWindow *st, int delta)
{
    StTab *cur = current_tab(st);
    int n = tab_count(st);
    if (!cur || n == 0)
        return;
    int idx = tab_index(cur);
    select_index(st, ((idx + delta) % n + n) % n);
}

/* ------------------------------------------------------------------ */
/* Keyboard shortcuts                                                 */

#define SHORTCUT(name) \
    static gboolean name(GtkWidget *w, GVariant *args, gpointer data)
#define UNUSED (void)w; (void)args

SHORTCUT(sc_close_tab) { UNUSED; tab_close(current_tab(data)); return TRUE; }
SHORTCUT(sc_next_tab)  { UNUSED; select_relative(data, +1); return TRUE; }
SHORTCUT(sc_prev_tab)  { UNUSED; select_relative(data, -1); return TRUE; }
SHORTCUT(sc_move_down) { UNUSED; tab_move(current_tab(data), +1); return TRUE; }
SHORTCUT(sc_move_up)   { UNUSED; tab_move(current_tab(data), -1); return TRUE; }

SHORTCUT(sc_goto_tab)
{
    (void)w;
    select_index(data, g_variant_get_int32(args));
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
 * stackterm draws its own frame (client-side decorations) in the colours of
 * the labwc theme, so the title bar and the tab strip form one surface.
 * Window buttons are drawn like the tab icons: 1.5px strokes in the
 * button's text colour.
 */

typedef enum { GLYPH_MINIMIZE, GLYPH_MAXIMIZE, GLYPH_CLOSE } Glyph;

static void glyph_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
    Glyph glyph = GPOINTER_TO_INT(data);
    GdkRGBA color;
    gtk_widget_get_color(GTK_WIDGET(area), &color);
    gdk_cairo_set_source_rgba(cr, &color);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    const double s = 9, x = (w - s) / 2.0, y = (h - s) / 2.0;
    switch (glyph) {
    case GLYPH_MINIMIZE:
        cairo_move_to(cr, x + 0.75, y + s - 0.75);
        cairo_line_to(cr, x + s - 0.75, y + s - 0.75);
        break;
    case GLYPH_MAXIMIZE: {
        GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(area));
        if (GTK_IS_WINDOW(root) && gtk_window_is_maximized(GTK_WINDOW(root))) {
            /* restore: two overlapping frames */
            cairo_rectangle(cr, x + 0.75, y + 2.75, s - 3.5, s - 3.5);
            cairo_move_to(cr, x + 2.75, y + 2.75);
            cairo_line_to(cr, x + 2.75, y + 0.75);
            cairo_line_to(cr, x + s - 0.75, y + 0.75);
            cairo_line_to(cr, x + s - 0.75, y + s - 2.75);
            cairo_line_to(cr, x + s - 2.75, y + s - 2.75);
        } else {
            cairo_rectangle(cr, x + 0.75, y + 0.75, s - 1.5, s - 1.5);
        }
        break;
    }
    case GLYPH_CLOSE:
        cairo_move_to(cr, x + 0.75, y + 0.75);
        cairo_line_to(cr, x + s - 0.75, y + s - 0.75);
        cairo_move_to(cr, x + s - 0.75, y + 0.75);
        cairo_line_to(cr, x + 0.75, y + s - 0.75);
        break;
    }
    cairo_stroke(cr);
}

static void on_minimize(GtkButton *b, StWindow *st) { (void)b; gtk_window_minimize(st->window); }
static void on_close(GtkButton *b, StWindow *st)    { (void)b; gtk_window_close(st->window); }

static void on_maximize(GtkButton *b, StWindow *st)
{
    (void)b;
    if (gtk_window_is_maximized(st->window))
        gtk_window_unmaximize(st->window);
    else
        gtk_window_maximize(st->window);
}

/*
 * Switching full screen or maximized can make the compositor hand keyboard
 * focus to another surface (a panel or the desktop) a few milliseconds later.
 * When the window loses focus right after such a switch, ask for it back.
 */
static void on_window_state_changed(GObject *obj, GParamSpec *pspec, StWindow *st)
{
    (void)obj; (void)pspec;
    st->state_changed_at = g_get_monotonic_time();
}

static void on_active_changed(GObject *obj, GParamSpec *pspec, StWindow *st)
{
    (void)obj; (void)pspec;
    if (!gtk_window_is_active(st->window) &&
        g_get_monotonic_time() - st->state_changed_at < G_USEC_PER_SEC)
        gtk_window_present(st->window);
}

static void on_maximized_changed(GObject *obj, GParamSpec *pspec, StWindow *st)
{
    (void)obj; (void)pspec;
    gtk_widget_queue_draw(st->max_glyph);
    /* the button restores when maximized: say so in its title bar hint */
    GtkWidget *button = gtk_widget_get_parent(st->max_glyph);
    const char *old = g_object_get_data(G_OBJECT(button), "st-hint");
    const char *hint = gtk_window_is_maximized(st->window) ? "Restore" : "Maximize";
    g_object_set_data(G_OBJECT(button), "st-hint", (gpointer)hint);
    if (st->hint_right && st->hint_right == old)
        set_right_hint(st, hint);
}

static GtkWidget *title_button(Glyph glyph, const char *tooltip, GCallback cb,
                               StWindow *st, GtkWidget **glyph_out)
{
    GtkWidget *area = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(area), 12);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area), 12);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), glyph_draw,
                                   GINT_TO_POINTER(glyph), NULL);
    GtkWidget *button = gtk_button_new();
    gtk_button_set_child(GTK_BUTTON(button), area);
    gtk_widget_add_css_class(button, "flat");
    gtk_widget_add_css_class(button, "st-wbutton");
    if (glyph == GLYPH_CLOSE)
        gtk_widget_add_css_class(button, "st-wclose");
    gtk_widget_set_focusable(button, FALSE);
    g_object_set_data(G_OBJECT(button), "st-tooltip", (gpointer)tooltip);
    g_signal_connect(button, "clicked", cb, st);
    if (glyph_out)
        *glyph_out = area;
    return button;
}

static void build_titlebar(StWindow *st)
{
    /* Terminal title on the left, lined up with the terminal text below it:
     * a spacer as wide as the sidebar, then the terminal's text padding. */
    st->title_pad = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    GtkSizeGroup *group = gtk_size_group_new(GTK_SIZE_GROUP_HORIZONTAL);
    gtk_size_group_add_widget(group, st->title_pad);
    gtk_size_group_add_widget(group, st->sidebar);
    g_object_unref(group);

    st->title = gtk_label_new("StackTerm");
    gtk_label_set_ellipsize(GTK_LABEL(st->title), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(st->title), 0.0f);
    gtk_widget_set_hexpand(st->title, TRUE);
    gtk_widget_set_margin_start(st->title, 12);  /* = vte-terminal left padding */
    gtk_widget_set_margin_end(st->title, 12);
    gtk_widget_add_css_class(st->title, "st-title");

    /* Application name on the right, next to the window buttons */
    GtkWidget *app_name = gtk_label_new("StackTerm");
    gtk_widget_set_margin_end(app_name, 8);
    gtk_widget_add_css_class(app_name, "st-appname");

    static char *version_info;
    if (!version_info)
        version_info = g_strdup_printf("StackTerm %s · GTK %u.%u.%u · VTE %u.%u.%u", VERSION,
                                       gtk_get_major_version(), gtk_get_minor_version(),
                                       gtk_get_micro_version(), vte_get_major_version(),
                                       vte_get_minor_version(), vte_get_micro_version());
    hint_attach(st, app_name, version_info, TRUE);

    /* right-hand hints for the app name and window buttons */
    st->hint_label = gtk_label_new("");
    gtk_widget_set_margin_end(st->hint_label, 12);
    gtk_widget_add_css_class(st->hint_label, "st-appname");
    gtk_widget_set_visible(st->hint_label, FALSE);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_append(GTK_BOX(buttons), title_button(GLYPH_MINIMIZE, "Minimize",
                                                  G_CALLBACK(on_minimize), st, NULL));
    gtk_box_append(GTK_BOX(buttons), title_button(GLYPH_MAXIMIZE, "Maximize",
                                                  G_CALLBACK(on_maximize), st, &st->max_glyph));
    gtk_box_append(GTK_BOX(buttons), title_button(GLYPH_CLOSE, "Close",
                                                  G_CALLBACK(on_close), st, NULL));

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_append(GTK_BOX(bar), st->title_pad);
    gtk_box_append(GTK_BOX(bar), st->title);
    gtk_box_append(GTK_BOX(bar), st->hint_label);
    gtk_box_append(GTK_BOX(bar), app_name);
    gtk_box_append(GTK_BOX(bar), buttons);
    for (GtkWidget *b = gtk_widget_get_first_child(buttons); b; b = gtk_widget_get_next_sibling(b))
        hint_attach(st, b, g_object_get_data(G_OBJECT(b), "st-tooltip"), TRUE);

    /* drag to move, double-click to maximize, right-click for labwc's window menu */
    GtkWidget *handle = gtk_window_handle_new();
    gtk_window_handle_set_child(GTK_WINDOW_HANDLE(handle), bar);
    gtk_widget_add_css_class(handle, "st-titlebar");
    gtk_window_set_titlebar(st->window, handle);

    g_signal_connect(st->window, "notify::maximized", G_CALLBACK(on_maximized_changed), st);
    g_signal_connect(st->window, "notify::maximized", G_CALLBACK(on_window_state_changed), st);
    g_signal_connect(st->window, "notify::fullscreened", G_CALLBACK(on_window_state_changed), st);
    g_signal_connect(st->window, "notify::is-active", G_CALLBACK(on_active_changed), st);
}

/* ------------------------------------------------------------------ */
/* Window                                                             */

static const char *css =
    ".st-sidebar { background: var(--st-frame); }"
    ".st-sidebar scrolledwindow, .st-sidebar viewport, .st-sidebar list"
    "  { background: transparent; }"
    ".st-sidebar row { padding: 6px 0; margin: 2px 4px; border-radius: 6px; color: var(--st-text-dim); }"
    ".st-sidebar .st-parked { margin-bottom: 4px; }"
    ".st-sidebar .st-dropline { background: var(--st-text-strong); border-radius: 1px; }"
    ".st-sidebar :drop(active) { box-shadow: none; }"
    /* no backgrounds: hovered and selected icons are just drawn brighter */
    ".st-sidebar row, .st-sidebar row:hover, .st-sidebar row:selected,"
    ".st-sidebar row:selected:hover, .st-sidebar row:focus"
    "  { background: none; box-shadow: none; outline: none; }"
    ".st-sidebar row:hover, .st-sidebar row:selected { color: var(--st-text-strong); }"
    ".st-activity { font-size: var(--st-size-tiny); color: var(--st-warning); margin: 0 2px 0 0; }"
    ".st-sidebar .st-add { margin: 0 4px 2px; padding: 2px 0 6px; min-height: 0;"
    "  border-radius: 6px; color: var(--st-text-dim); }"
    ".st-sidebar .st-add:hover { background: none; box-shadow: none; color: var(--st-text-strong); }"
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
    ".st-titlebar { background: var(--st-frame); min-height: 29px; }"
    ".st-title { font-family: var(--st-font-ui); font-size: var(--st-size-label); font-weight: bold; color: var(--st-text); }"
    ".st-title:backdrop { color: var(--st-text-backdrop); }"
    ".st-appname { font-family: var(--st-font-ui); font-size: var(--st-size-label); color: var(--st-text-dim); }"
    ".st-appname:backdrop { color: var(--st-text-backdrop); }"
    ".st-wbutton { min-width: 30px; min-height: 29px; padding: 0; margin: 0;"
    "  border-radius: 0; color: var(--st-text); background: none; box-shadow: none; }"
    ".st-wbutton:backdrop { color: var(--st-text-backdrop); }"
    ".st-wbutton:hover { background: var(--st-frame-hover); }"
    ".st-wclose:hover { background: var(--st-danger); color: var(--st-danger-fill-text); }"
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

    /* Toolbar with one icon per tab */
    st->list = GTK_LIST_BOX(gtk_list_box_new());
    st->parked = GTK_LIST_BOX(gtk_list_box_new());
    /* SINGLE, not BROWSE: one list must be able to have nothing selected */
    gtk_list_box_set_selection_mode(st->list, GTK_SELECTION_SINGLE);
    gtk_list_box_set_selection_mode(st->parked, GTK_SELECTION_SINGLE);
    g_signal_connect(st->list, "row-selected", G_CALLBACK(on_row_selected), st);
    g_signal_connect(st->parked, "row-selected", G_CALLBACK(on_row_selected), st);
    gtk_widget_set_valign(GTK_WIDGET(st->parked), GTK_ALIGN_END);
    gtk_widget_add_css_class(GTK_WIDGET(st->parked), "st-parked");

    GtkWidget *add = st->add = gtk_button_new();
    GtkWidget *plus = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(plus), PLUS_SIZE);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(plus), PLUS_SIZE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(plus), plus_draw, NULL, NULL);
    gtk_widget_set_halign(plus, GTK_ALIGN_CENTER);
    gtk_button_set_child(GTK_BUTTON(add), plus);
    gtk_widget_add_css_class(add, "flat");
    gtk_widget_add_css_class(add, "st-add");
    gtk_widget_set_focusable(add, FALSE);
    g_signal_connect(add, "clicked", G_CALLBACK(on_add_clicked), st);

    /* The + button sits right below the last tab */
    GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_valign(column, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(column), GTK_WIDGET(st->list));
    gtk_box_append(GTK_BOX(column), add);
    hint_attach(st, add, "New tab (Ctrl+T)", FALSE);

    GtkWidget *scroller = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller),
                                   GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), column);
    gtk_widget_set_vexpand(scroller, TRUE);

    GtkWidget *inner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(inner), scroller);
    gtk_box_append(GTK_BOX(inner), GTK_WIDGET(st->parked));

    /* the drop line floats over the icons while a tab is dragged */
    st->drop_line = gtk_drawing_area_new();
    gtk_widget_add_css_class(st->drop_line, "st-dropline");
    gtk_widget_set_size_request(st->drop_line, -1, 2);
    gtk_widget_set_valign(st->drop_line, GTK_ALIGN_START);
    gtk_widget_set_margin_start(st->drop_line, 8);
    gtk_widget_set_margin_end(st->drop_line, 8);
    gtk_widget_set_can_target(st->drop_line, FALSE);
    gtk_widget_set_visible(st->drop_line, FALSE);

    st->sidebar_area = gtk_overlay_new();
    gtk_overlay_set_child(GTK_OVERLAY(st->sidebar_area), inner);
    gtk_overlay_add_overlay(GTK_OVERLAY(st->sidebar_area), st->drop_line);
    gtk_widget_set_vexpand(st->sidebar_area, TRUE);

    GtkDropTarget *drop = gtk_drop_target_new(GTK_TYPE_LIST_BOX_ROW, GDK_ACTION_MOVE);
    g_signal_connect(drop, "motion", G_CALLBACK(on_drop_motion), st);
    g_signal_connect(drop, "enter", G_CALLBACK(on_drop_motion), st);
    g_signal_connect(drop, "leave", G_CALLBACK(on_drop_leave), st);
    g_signal_connect(drop, "drop", G_CALLBACK(on_drop), st);
    gtk_widget_add_controller(st->sidebar_area, GTK_EVENT_CONTROLLER(drop));

    st->sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(st->sidebar, "st-sidebar");
    gtk_widget_set_size_request(st->sidebar, 44, -1);
    gtk_box_append(GTK_BOX(st->sidebar), st->sidebar_area);
    build_menu(st);

    GtkGesture *middle = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(middle), GDK_BUTTON_MIDDLE);
    g_signal_connect(middle, "pressed", G_CALLBACK(on_sidebar_middle), st);
    gtk_widget_add_controller(st->sidebar, GTK_EVENT_CONTROLLER(middle));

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
    stack_theme_client_init(on_theme_changed, app);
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
