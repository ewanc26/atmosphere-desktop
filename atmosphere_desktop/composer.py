"""A small GTK 4 window for writing a post, used by "Share" / "Open with".

File managers on every desktop offer the .desktop entry for images and text
files, so this is the cross-desktop share target. The posting itself is the
same code as the "post" command.
"""

from __future__ import annotations

import threading
from pathlib import Path

from .post import MAX_GRAPHEMES, MAX_IMAGES, grapheme_count

IMAGE_SUFFIXES = {".png", ".jpg", ".jpeg", ".webp", ".gif", ".bmp", ".avif", ".heic"}


def split_files(paths: list[str]) -> tuple[str, list[Path]]:
    """Text from text files, plus image paths, from what the file manager passed."""
    texts, images = [], []
    for raw in paths:
        p = Path(raw[len("file://"):] if raw.startswith("file://") else raw)
        if p.suffix.lower() in IMAGE_SUFFIXES:
            images.append(p)
        elif p.is_file() and p.stat().st_size <= 16384:
            texts.append(p.read_text(errors="replace").strip())
    return "\n\n".join(t for t in texts if t), images


def _thumbnail(Gtk, path: Path):
    """A preview that honours the EXIF rotation, as the upload does."""
    try:
        import gi

        gi.require_version("GdkPixbuf", "2.0")
        gi.require_version("Gdk", "4.0")
        from gi.repository import Gdk, GdkPixbuf, GLib

        pix = GdkPixbuf.Pixbuf.new_from_file_at_scale(str(path), 256, 256, True)
        pix = pix.apply_embedded_orientation() or pix
        return Gtk.Picture.new_for_paintable(Gdk.Texture.new_for_pixbuf(pix))
    except (ImportError, ValueError, GLib.Error):
        return Gtk.Picture.new_for_filename(str(path))


def run(publish, paths: list[str], text: str = "", web_url=None) -> int:
    """publish(text, [(bytes, alt)]) -> at:// URI. Returns a process exit code."""
    import gi

    gi.require_version("Gtk", "4.0")
    from gi.repository import GLib, Gtk

    file_text, images = split_files(paths)
    text = "\n\n".join(t for t in (text, file_text) if t)
    result = {"code": 1}

    app = Gtk.Application(application_id="uk.ewancroft.AtmosphereDesktop.Composer")

    def activate(app):
        win = Gtk.ApplicationWindow(application=app, title="New post")
        win.set_default_size(480, 360)
        box = Gtk.Box(orientation=Gtk.Orientation.VERTICAL, spacing=8,
                      margin_top=12, margin_bottom=12, margin_start=12, margin_end=12)
        win.set_child(box)

        view = Gtk.TextView(wrap_mode=Gtk.WrapMode.WORD_CHAR, vexpand=True, accepts_tab=False)
        view.get_buffer().set_text(text)
        frame = Gtk.ScrolledWindow(child=view, min_content_height=120)
        box.append(frame)

        alts = []
        for p in images[:MAX_IMAGES]:
            row = Gtk.Box(spacing=8)
            pic = _thumbnail(Gtk, p)
            pic.set_size_request(64, 64)
            if hasattr(pic, "set_content_fit"):  # GTK 4.8+
                pic.set_content_fit(Gtk.ContentFit.COVER)
            alt = Gtk.Entry(placeholder_text=f"Describe {p.name} (alt text)", hexpand=True,
                            valign=Gtk.Align.CENTER)
            row.append(pic)
            row.append(alt)
            box.append(row)
            alts.append((p, alt))
        if len(images) > MAX_IMAGES:
            box.append(Gtk.Label(label=f"Only the first {MAX_IMAGES} images can be posted.", xalign=0))

        status = Gtk.Label(xalign=0, wrap=True)
        bar = Gtk.Box(spacing=8)
        count = Gtk.Label(hexpand=True, xalign=0)
        cancel = Gtk.Button(label="Cancel")
        send = Gtk.Button(label="Post")
        send.add_css_class("suggested-action")
        for w in (count, cancel, send):
            bar.append(w)
        box.append(status)
        box.append(bar)

        def body():
            buf = view.get_buffer()
            return buf.get_text(buf.get_start_iter(), buf.get_end_iter(), False)

        def update(*_):
            n = grapheme_count(body())
            count.set_text(f"{MAX_GRAPHEMES - n}")
            send.set_sensitive(0 < n <= MAX_GRAPHEMES or (n == 0 and bool(alts)))

        def done(uri, error):
            if error:
                status.set_text(f"Not posted: {error}")
                send.set_sensitive(True)
                return False
            result["code"] = 0
            status.set_text(f"Posted: {web_url(uri) if web_url else uri}")
            GLib.timeout_add_seconds(2, lambda: (win.close(), False)[1])
            return False

        def post(_btn):
            send.set_sensitive(False)
            status.set_text("Posting…")
            items = [(p, a.get_text()) for p, a in alts]
            content = body()

            def work():
                try:
                    uri = publish(content, [(p.read_bytes(), alt) for p, alt in items])
                    GLib.idle_add(done, uri, None)
                except Exception as e:  # shown in the window
                    GLib.idle_add(done, None, str(e))
            threading.Thread(target=work, daemon=True).start()

        view.get_buffer().connect("changed", update)
        cancel.connect("clicked", lambda *_: win.close())
        send.connect("clicked", post)
        update()
        win.present()

    app.connect("activate", activate)
    app.run([])
    return result["code"]
