#!/usr/bin/env python3
"""Review-before-insert dictation window for StickC2.

Opened by the Rust bridge when button A goes down. It takes focus before
Vocalinux produces text, so Vocalinux's clipboard paste lands in this window
instead of the application underneath. The text is editable here.

Enter (button B single click) inserts and submits: copy draft, close window
(focus returns to the previous application), paste via ydotool, then press
Enter. A second B click within the double-click window opens a Discard
confirmation.
"""

from __future__ import annotations

import os
import shutil
import signal
import subprocess
import sys
import time

DOUBLE_CLICK_MS = 420
APP_TITLE = "StickC2 Dictation Review"


def setup_session_env() -> None:
    """Fill in session variables when started from a system service."""
    uid = os.getuid()
    runtime_dir = f"/run/user/{uid}"
    os.environ.setdefault("XDG_RUNTIME_DIR", runtime_dir)
    os.environ.setdefault("DBUS_SESSION_BUS_ADDRESS", f"unix:path={runtime_dir}/bus")
    os.environ.setdefault("XDG_SESSION_TYPE", "wayland")
    if not os.environ.get("WAYLAND_DISPLAY"):
        try:
            for name in sorted(os.listdir(runtime_dir)):
                if name.startswith("wayland-") and not name.endswith(".lock"):
                    os.environ["WAYLAND_DISPLAY"] = name
                    break
        except OSError:
            pass
    if os.path.exists("/run/ydotoold/socket"):
        os.environ.setdefault("YDOTOOL_SOCKET", "/run/ydotoold/socket")


def log(message: str) -> None:
    print(f"stickc2-review: {message}", flush=True)


def check_only() -> int:
    import gi

    gi.require_version("Gtk", "3.0")
    from gi.repository import Gtk

    log(f"GTK {Gtk.get_major_version()}.{Gtk.get_minor_version()} ok")
    return 0


def main() -> int:
    if "--check" in sys.argv[1:]:
        return check_only()

    setup_session_env()

    import gi

    gi.require_version("Gtk", "3.0")
    gi.require_version("Gdk", "3.0")
    from gi.repository import Gdk, GLib, Gtk

    class ReviewWindow:
        def __init__(self) -> None:
            self.pending_insert: int | None = None
            self.window = Gtk.Window(title=APP_TITLE)
            self.window.set_default_size(640, 170)
            self.window.set_position(Gtk.WindowPosition.CENTER)
            self.window.set_keep_above(True)
            self.window.set_border_width(14)
            self.window.connect("delete-event", self.on_delete)
            self.window.connect("map-event", lambda *_: self.focus_entry())

            outer = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8)
            self.window.add(outer)

            title = Gtk.Label()
            title.set_markup("<b>Review dictation before inserting</b>")
            title.set_xalign(0.0)
            outer.pack_start(title, False, False, 0)

            hint = Gtk.Label(
                label="Hold A and speak.  B click = Insert + Enter  •  B double-click = Discard",
            )
            hint.set_xalign(0.0)
            hint.get_style_context().add_class("dim-label")
            outer.pack_start(hint, False, False, 0)

            self.entry = Gtk.Entry()
            self.entry.set_placeholder_text("Waiting for dictation…")
            self.entry.set_activates_default(False)
            self.entry.connect("activate", self.on_enter)
            self.entry.connect("changed", self.on_changed)
            outer.pack_start(self.entry, False, False, 0)

            bottom = Gtk.Box(orientation=Gtk.Orientation.HORIZONTAL, spacing=8)
            outer.pack_start(bottom, False, False, 0)

            self.status = Gtk.Label(label="Draft: empty")
            self.status.set_xalign(0.0)
            self.status.get_style_context().add_class("dim-label")
            bottom.pack_start(self.status, True, True, 0)

            discard = Gtk.Button(label="Discard")
            discard.connect("clicked", lambda *_: self.ask_discard())
            bottom.pack_start(discard, False, False, 0)

            self.insert_button = Gtk.Button(label="Insert")
            self.insert_button.get_style_context().add_class("suggested-action")
            self.insert_button.connect("clicked", lambda *_: self.insert_and_close())
            bottom.pack_start(self.insert_button, False, False, 0)

            self.window.show_all()
            self.present()

        def focus_entry(self) -> bool:
            self.entry.grab_focus()
            return False

        def present(self) -> None:
            self.window.deiconify()
            self.window.present()
            self.entry.grab_focus()

        def on_changed(self, entry: Gtk.Entry) -> None:
            count = len(entry.get_text())
            self.status.set_text(
                "Draft: empty" if count == 0 else f"Draft: {count} characters"
            )

        def cancel_pending(self) -> None:
            if self.pending_insert is not None:
                GLib.source_remove(self.pending_insert)
                self.pending_insert = None

        def on_enter(self, _entry: Gtk.Entry) -> None:
            # First Enter schedules Insert after the double-click window; a
            # second Enter inside that window is a double-click -> Discard.
            if self.pending_insert is not None:
                self.cancel_pending()
                self.ask_discard()
                return

            def fire() -> bool:
                self.pending_insert = None
                self.insert_and_close()
                return False

            self.pending_insert = GLib.timeout_add(DOUBLE_CLICK_MS, fire)

        def ask_discard(self) -> None:
            self.cancel_pending()
            if not self.entry.get_text():
                Gtk.main_quit()
                return
            dialog = Gtk.MessageDialog(
                transient_for=self.window,
                modal=True,
                message_type=Gtk.MessageType.QUESTION,
                buttons=Gtk.ButtonsType.NONE,
                text="Discard this dictation?",
            )
            dialog.format_secondary_text(
                "The draft will be deleted and nothing will be inserted."
            )
            dialog.add_buttons(
                "Cancel", Gtk.ResponseType.CANCEL,
                "Discard", Gtk.ResponseType.OK,
            )
            dialog.set_default_response(Gtk.ResponseType.CANCEL)
            response = dialog.run()
            dialog.destroy()
            if response == Gtk.ResponseType.OK:
                log("draft discarded")
                Gtk.main_quit()
            else:
                self.present()

        def insert_and_close(self, submit: bool = True) -> None:
            self.cancel_pending()
            text = self.entry.get_text()
            if not text:
                Gtk.main_quit()
                return

            # Clipboard paste is what Vocalinux's ydotool backend uses too.
            try:
                subprocess.run(
                    ["wl-copy"],
                    input=text.encode(),
                    stdout=subprocess.DEVNULL,
                    stderr=subprocess.DEVNULL,
                    check=True,
                    timeout=3,
                    env=os.environ,
                )
            except (OSError, subprocess.SubprocessError) as error:
                log(f"clipboard copy failed: {error}")
                self.status.set_text("Clipboard copy failed — draft kept")
                return

            # Close/hide first so the previously focused application gets
            # keyboard focus back, then paste into it.
            self.window.hide()
            while Gtk.events_pending():
                Gtk.main_iteration_do(False)
            time.sleep(0.3)

            ydotool = shutil.which("ydotool")
            if not ydotool:
                log("ydotool not found; text is on the clipboard only")
            else:
                def key(*codes: str) -> bool:
                    try:
                        result = subprocess.run(
                            [ydotool, "key", *codes],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL,
                            check=False,
                            timeout=3,
                            env=os.environ,
                        )
                        return result.returncode == 0
                    except (OSError, subprocess.SubprocessError) as error:
                        log(f"ydotool failed: {error}")
                        return False

                if key("29:1", "47:1", "47:0", "29:0"):
                    if submit:
                        # Let the paste land, then confirm/submit with Enter in
                        # the same B click instead of requiring a second press.
                        time.sleep(0.25)
                        key("28:1", "28:0")
                        log(f"inserted {len(text)} characters and pressed Enter")
                    else:
                        # Auto-commit of a previous draft before a new hold:
                        # keep the text but do not submit the target form.
                        log(f"inserted {len(text)} characters (previous draft, no Enter)")
                else:
                    log("paste failed; draft not submitted")
            Gtk.main_quit()

        def on_delete(self, *_args: object) -> bool:
            log("draft window closed without inserting")
            Gtk.main_quit()
            return True

        def on_usr1(self) -> bool:
            self.present()
            return False

        def commit_previous(self) -> bool:
            # The bridge asks for this before starting a new dictation, so an
            # earlier unconfirmed draft is inserted instead of being appended
            # to the next draft (and later deleted along with it). Don't press
            # Enter here: this is preservation, not a user confirmation.
            self.insert_and_close(submit=False)
            return False

        def on_term(self) -> bool:
            Gtk.main_quit()
            return False

    app = ReviewWindow()
    signal.signal(signal.SIGUSR1, lambda *_: GLib.idle_add(app.on_usr1))
    signal.signal(signal.SIGUSR2, lambda *_: GLib.idle_add(app.commit_previous))
    signal.signal(signal.SIGTERM, lambda *_: GLib.idle_add(app.on_term))
    signal.signal(signal.SIGINT, lambda *_: GLib.idle_add(app.on_term))
    Gtk.main()
    return 0


if __name__ == "__main__":
    sys.exit(main())
