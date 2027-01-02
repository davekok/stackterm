# stackterm

A small GTK4 + VTE terminal app with vertical tabs.

![StackTerm with five tabs: a shell, nano, Claude Code, top and a parked shell](docs/screenshot.png)

Each tab shows as a small terminal frame with its number inside; the number
stays when the tab moves, and a new tab takes the lowest free one. While a
full-screen text program runs, the frame shows that program instead: an
editor (nano, vim, emacs, ...), a file manager (mc, ranger, ...), a system
monitor (top, htop, ...) or an orange asterisk for Claude Code. An orange dot
marks new output in a background tab. Hover an icon to see the tab's title in
the title bar.

stackterm draws its own title bar and frame in the theme's frame colour,
so the title bar and tab strip form one surface. Drag the title bar to
move, double-click it to maximize, right-click it for the compositor's
window menu.

## Theme

StackTerm takes its colours from the Stack theme: the title bar, the tab
strip, and the terminal's text, background, cursor and 16-colour palette
(Tango in Stack Dark). When libstacktheme (from
[stack-theme](https://github.com/davekok/stack-theme)) is installed,
StackTerm follows the theme in `~/.stack/themes/default.stack-theme` and
changes along with it while it runs; it also sets GTK's light or dark
variant to match. Without the library it uses the built-in Stack Dark
colours. [stack-ui](https://github.com/davekok/stack-ui), the library the
Stack apps share, loads the theme library at run time, so neither building
nor running StackTerm needs it.

## Build

    su -c 'apt install build-essential pkg-config stack-ui-dev libgtk-4-dev libvte-2.91-gtk4-dev'
    make
    ./stackterm
    make install        # to ~/.local: binary, .desktop file and icon
                        # (PREFIX=/usr/local to change)

## Running a command

    stackterm -e COMMAND [ARG...]

runs COMMAND instead of your shell (`stackterm -e btop`, say), in a new tab
of the window last used, or a new window if there is none. The tab closes
when COMMAND ends; if it fails, the tab stays to show its exit status.
Without `-e`, every launch opens a window in the directory it was started
in.

## Keys

| Keys                        | Action                         |
|-----------------------------|--------------------------------|
| Ctrl+T                      | New tab (same directory)       |
| Ctrl+Shift+T                | Send ^T to the program         |
| Ctrl+Shift+W                | Close tab                      |
| Ctrl+Shift+N                | New window                     |
| Ctrl+PgUp / Ctrl+PgDn       | Previous / next tab            |
| Ctrl+Shift+PgUp / PgDn      | Move tab up / down             |
| Alt+1 … Alt+9               | Go to the tab with that number |
| Ctrl+C / Ctrl+V             | Copy (or interrupt) / paste    |
| Ctrl+Shift+C / Ctrl+Shift+V | Send ^C / ^V to the program    |
| Ctrl+= / Ctrl+- / Ctrl+0    | Zoom in / out / reset          |
| Ctrl+Shift+B                | Toggle sidebar                 |
| F11                         | Toggle full screen             |

Middle-click in the terminal copies the selected text to the clipboard;
right-click pastes the clipboard. Programs that use the mouse, such as mc,
still get their right-clicks, but not the middle button.

Drag a tab icon to reorder it; drop it in the empty space at the bottom to
park it, or drag a parked tab up among the others to unpark it.
Middle-click a tab icon to park it at the bottom of the sidebar (several can
be parked there); middle-click a parked tab to move it back to the end of the
tabs at the top. Shift+middle-click a tab icon to close it. Middle-click empty
sidebar space for a new tab.
Right-click a tab icon for Park (or Unpark), Pin, Close tab, and Move to
top / up / down / to bottom. A pinned tab moves to the pins at the top,
above a line; it isn't parked or closed from the sidebar or with Ctrl+W
(its shell exiting still closes it). Drag a tab in among the pins to pin it,
or out of them to unpin it. Pins last as long as the window. Tab titles come from the shell's
window-title escape sequence (Debian's default bash prompt sets it).

## License

StackTerm is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. See [LICENSE](LICENSE).
