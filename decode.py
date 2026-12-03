"""Read one wallpaper frame and write little endian dimensions and RGBA pixels."""
import struct
import sys
import warnings

from PIL import Image, ImageOps

FORMATS = ("PNG", "JPEG", "WEBP", "GIF", "BMP", "TIFF")
Image.MAX_IMAGE_PIXELS = 45_000_000
warnings.simplefilter("error", Image.DecompressionBombWarning)


def main():
    path, width, height = sys.argv[1:]
    width, height = int(width), int(height)
    with Image.open(path, formats=FORMATS) as image:
        orientation = image.getexif().get(274, 1)
        bounds = (height, width) if orientation in (5, 6, 7, 8) else (width, height)
        image.draft("RGB", bounds)
        image.thumbnail(bounds, Image.Resampling.LANCZOS)
        with ImageOps.exif_transpose(image) as oriented:
            with oriented.convert("RGBA") as rgba:
                out = sys.stdout.buffer
                out.write(struct.pack("<II", *rgba.size))
                out.write(rgba.tobytes())


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, Image.DecompressionBombWarning, Image.DecompressionBombError) as error:
        sys.exit(str(error))
