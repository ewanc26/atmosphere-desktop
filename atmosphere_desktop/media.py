"""Prepare images for posting: strip metadata, read dimensions, shrink if needed.

Photos often carry EXIF with GPS coordinates and camera serial numbers.
Everything except the pixels is removed before upload, in pure Python, so it
happens even without GdkPixbuf. GdkPixbuf is only needed to shrink or
convert an image that is too large or not JPEG/PNG.
"""

from __future__ import annotations

import struct
import zlib

JPEG, PNG = b"\xff\xd8\xff", b"\x89PNG\r\n\x1a\n"
MAX_POST_IMAGE_BYTES = 1_000_000  # app.bsky.embed.images#image maxSize
MAX_POST_DIMENSION = 2000


class MediaError(ValueError):
    pass


def strip_jpeg(data: bytes) -> bytes:
    """Drop APPn (EXIF, XMP, ICC excepted) and COM segments from a JPEG."""
    if not data.startswith(b"\xff\xd8"):
        raise MediaError("not a JPEG")
    out, i = [b"\xff\xd8"], 2
    while i < len(data):
        if data[i] != 0xFF:
            raise MediaError("JPEG is corrupt")
        while i < len(data) and data[i] == 0xFF:  # fill bytes
            i += 1
        if i >= len(data):
            raise MediaError("JPEG is truncated")
        marker = data[i]
        i += 1
        if marker in (0xD8, 0x01) or 0xD0 <= marker <= 0xD7:
            out.append(bytes((0xFF, marker)))
            continue
        if marker == 0xD9:
            out.append(b"\xff\xd9")
            break
        if i + 2 > len(data):
            raise MediaError("JPEG is truncated")
        (length,) = struct.unpack(">H", data[i:i + 2])
        seg = data[i - 2:i + length]
        if len(seg) != length + 2:
            raise MediaError("JPEG is truncated")
        i += length
        keep_icc = marker == 0xE2 and seg[4:16] == b"ICC_PROFILE\x00"
        # APP0 (JFIF/JFXX) and the ICC colour profile carry no personal data.
        if (0xE1 <= marker <= 0xEF and not keep_icc) or marker == 0xFE:
            continue
        out.append(seg)
        if marker == 0xDA:  # start of scan: the rest is image data up to EOI
            out.append(data[i:])
            return b"".join(out)
    return b"".join(out)


_PNG_DROP = {b"tEXt", b"zTXt", b"iTXt", b"eXIf", b"tIME"}


def strip_png(data: bytes) -> bytes:
    if not data.startswith(PNG):
        raise MediaError("not a PNG")
    out, i = [PNG], len(PNG)
    while i + 8 <= len(data):
        length, ctype = struct.unpack(">I4s", data[i:i + 8])
        chunk = data[i:i + 12 + length]
        if len(chunk) != 12 + length:
            raise MediaError("PNG is truncated")
        if zlib.crc32(chunk[4:8 + length]) != struct.unpack(">I", chunk[-4:])[0]:
            raise MediaError("PNG is corrupt")
        i += 12 + length
        if ctype not in _PNG_DROP:
            out.append(chunk)
        if ctype == b"IEND":
            return b"".join(out)
    raise MediaError("PNG is truncated")


def dimensions(data: bytes) -> tuple[int, int] | None:
    if data.startswith(PNG) and len(data) >= 24:
        return struct.unpack(">II", data[16:24])
    if data.startswith(b"\xff\xd8"):
        i = 2
        while i + 9 < len(data):
            if data[i] != 0xFF:
                return None
            marker = data[i + 1]
            if marker == 0xFF:
                i += 1
                continue
            (length,) = struct.unpack(">H", data[i + 2:i + 4])
            if 0xC0 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
                h, w = struct.unpack(">HH", data[i + 5:i + 9])
                return w, h
            i += 2 + length
    return None


def exif_orientation(data: bytes) -> int:
    """The EXIF orientation tag of a JPEG, or 1 (upright) if there is none."""
    i = 2
    while i + 4 <= len(data) and data[i] == 0xFF:
        marker = data[i + 1]
        if marker == 0xDA:
            break
        (length,) = struct.unpack(">H", data[i + 2:i + 4])
        seg = data[i + 4:i + 2 + length]
        if marker == 0xE1 and seg.startswith(b"Exif\x00\x00"):
            tiff = seg[6:]
            end = {b"II": "<", b"MM": ">"}.get(tiff[:2])
            if not end or len(tiff) < 8:
                return 1
            (ifd,) = struct.unpack(end + "I", tiff[4:8])
            if ifd + 2 > len(tiff):
                return 1
            (count,) = struct.unpack(end + "H", tiff[ifd:ifd + 2])
            for n in range(count):
                e = ifd + 2 + 12 * n
                if e + 12 > len(tiff):
                    break
                tag, typ = struct.unpack(end + "HH", tiff[e:e + 4])
                if tag == 0x0112 and typ == 3:
                    (value,) = struct.unpack(end + "H", tiff[e + 8:e + 10])
                    return value if 1 <= value <= 8 else 1
            return 1
        i += 2 + length
    return 1


def _reencode(data: bytes) -> bytes:
    try:
        import gi

        gi.require_version("GdkPixbuf", "2.0")
        from gi.repository import GdkPixbuf, GLib
    except (ImportError, ValueError) as e:
        raise MediaError("GdkPixbuf is needed to convert or shrink this image "
                         "(Debian/Ubuntu: gir1.2-gdkpixbuf-2.0)") from e
    try:
        loader = GdkPixbuf.PixbufLoader()
        loader.write(data)
        loader.close()
        pix = loader.get_pixbuf()
        pix = pix.apply_embedded_orientation() or pix
        w, h = pix.get_width(), pix.get_height()
        scale = min(1.0, MAX_POST_DIMENSION / max(w, h))
        for quality in (90, 80, 70, 60):
            p = pix if scale == 1.0 else pix.scale_simple(max(1, round(w * scale)), max(1, round(h * scale)),
                                                          GdkPixbuf.InterpType.BILINEAR)
            if p.get_has_alpha():
                p = p.composite_color_simple(p.get_width(), p.get_height(), GdkPixbuf.InterpType.NEAREST,
                                             255, 1, 0xFFFFFF, 0xFFFFFF)
            ok, out = p.save_to_bufferv("jpeg", ["quality"], [str(quality)])
            if ok and len(out) <= MAX_POST_IMAGE_BYTES:
                return bytes(out)
            scale *= 0.8
    except GLib.Error as e:
        hint = ""
        if e.matches(GdkPixbuf.pixbuf_error_quark(), GdkPixbuf.PixbufError.UNKNOWN_TYPE):
            hint = (" (GdkPixbuf has no loader for this format; for WebP install webp-pixbuf-loader, "
                    "for HEIC/AVIF libheif's gdk-pixbuf loader, or convert it to JPEG or PNG)")
        raise MediaError(f"image could not be decoded: {e.message}{hint}") from e
    raise MediaError("could not make the image small enough to post")


def prepare_post_image(data: bytes) -> tuple[bytes, str, tuple[int, int] | None]:
    """(bytes, MIME type, (width, height)) ready for uploadBlob."""
    if data.startswith(JPEG) and exif_orientation(data) != 1:
        # Stripping EXIF would drop the rotation, so rotate the pixels instead.
        data, mime = _reencode(data), "image/jpeg"
    elif data.startswith(JPEG):
        data, mime = strip_jpeg(data), "image/jpeg"
    elif data.startswith(PNG):
        data, mime = strip_png(data), "image/png"
    else:
        data, mime = _reencode(data), "image/jpeg"
    dims = dimensions(data)
    if len(data) > MAX_POST_IMAGE_BYTES or (dims and max(dims) > MAX_POST_DIMENSION * 2):
        data, mime = _reencode(data), "image/jpeg"
        dims = dimensions(data)
    return data, mime, dims
