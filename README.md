# omarchy-tiny-launcher

An app launcher that costs next to nothing, for Omarchy's Tiny (`omarchy system tiny on`), where Hyprland runs without the shell. Super+Space lays one empty bar over the status bar: type, and the best match's name completes in faint text after what you typed, with the other matches beside it.

Enter starts the selected app, Tab completes it, the left and right arrow keys step through the matches, the up and down arrow keys step through the last 25 launches, Backspace and Ctrl+Backspace delete a character or a word, Ctrl+U clears, and Esc closes. Running it again while it's open closes it, so one key both opens and closes it, and it closes when it loses the keyboard.

The apps are the desktop entries the Omarchy launcher lists, minus `default/omarchy/launcher.hides`, in the session's language, matched on their name, generic name, keywords and id. They start as the Omarchy launcher starts them: `uwsm-app -- gtk-launch`, and `omarchy-launch-tui` for an app run in a terminal.

It also runs omarchy commands, completed as Tab completes them in the terminal: the top words (`theme`, `system`, ...) match beside the apps, and after one and a space the bar completes each next word from `omarchy-cmd-complete`, so `theme set tok` and Tab gives `theme set tokyo-night`, and Enter runs it as `omarchy theme set tokyo-night` through `omarchy-cmd-run` (opening a terminal only when the command produces output, asks for input, or fails), completing the last word first if it's partway.

It is a plain Wayland client with no toolkit: one layer-shell surface on the focused monitor, text drawn with FreeType into shared memory, keys read with xkbcommon, in the current theme's colors. It takes about 80 KB on disk and about 1 MB of memory of its own, and only while it's open.

```
omarchy-tiny-launcher
```

Build with `make` (needs `wayland`, `wayland-protocols`, `freetype2`, `pixman`, `libxkbcommon` and a C compiler) and install with `make install`.
