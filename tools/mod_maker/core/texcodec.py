"""Texture pixels <-> RGBA images for the icon editor (BC3 and RGBA8, as the game's UI textures use).
Encoding uses etcpak, decoding texture2ddecoder; images are Pillow."""
import etcpak
import texture2ddecoder
from PIL import Image


def decode(kind, data, w, h):
    """A Pillow RGBA image."""
    if kind == 'RGBA8':
        return Image.frombytes('RGBA', (w, h), data)
    if kind == 'BC3':
        bw, bh = (w + 3) // 4 * 4, (h + 3) // 4 * 4
        bgra = texture2ddecoder.decode_bc3(data, bw, bh)
        img = Image.frombytes('RGBA', (bw, bh), bgra, 'raw', 'BGRA')
        return img.crop((0, 0, w, h)) if (bw, bh) != (w, h) else img
    raise ValueError('cannot show this texture format')


def encode(kind, img, w, h):
    """img (any mode) -> pixels of the given kind at w x h (the image must already be that size)."""
    img = img.convert('RGBA')
    if img.size != (w, h):
        raise ValueError('image is %dx%d, the texture %dx%d' % (img.size + (w, h)))
    if kind == 'RGBA8':
        return img.tobytes()
    if kind == 'BC3':
        bw, bh = (w + 3) // 4 * 4, (h + 3) // 4 * 4
        if (bw, bh) != (w, h):
            pad = Image.new('RGBA', (bw, bh))
            pad.paste(img, (0, 0))
            img = pad
        return etcpak.compress_bc3(img.tobytes(), bw, bh)
    raise ValueError('cannot write this texture format')


def fit(img, w, h, mode='fit'):
    """Scales an image to w x h: 'fit' (whole image, transparent borders), 'fill' (cover, cropped) or
    'stretch'."""
    img = img.convert('RGBA')
    if mode == 'stretch' or img.size == (w, h):
        return img.resize((w, h), Image.LANCZOS)
    sw, sh = img.size
    s = (min if mode == 'fit' else max)(w / sw, h / sh)
    nw, nh = max(1, round(sw * s)), max(1, round(sh * s))
    r = img.resize((nw, nh), Image.LANCZOS)
    out = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    out.paste(r, ((w - nw) // 2, (h - nh) // 2))
    return out
