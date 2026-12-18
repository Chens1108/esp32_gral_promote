# PlatformIO pre script: generate SPIFFS payloads that cannot be
# stored as text in git (binary .gz):
#   Grbl_Esp32/data/font.bin.gz   (builtin font, from fontdata/)
#   Grbl_Esp32/data/index.html.gz (minified web page, from webui/)
# Runs automatically on pio run / upload / uploadfs.
Import("env")
import gzip, hashlib, os, subprocess, sys

root = env["PROJECT_DIR"]
data_dir = os.path.join(root, "Grbl_Esp32", "data")
os.makedirs(data_dir, exist_ok=True)


def require_nonempty(path, what):
    if not os.path.isfile(path) or os.path.getsize(path) == 0:
        raise SystemExit("pre_build_web: %s missing or empty: %s" % (what, path))


# builtin font
font_out = os.path.join(data_dir, "font.bin.gz")
subprocess.check_call([sys.executable,
                       os.path.join(root, "tools", "build_builtin_font.py")])
require_nonempty(font_out, "font.bin.gz")

# web page gzip: webui/index.html (minified) is the single source.
# Runs on pio run/upload/uploadfs (pre: extra script), so the
# SPIFFS image always carries the page from the current checkout.
page_src = os.path.join(root, "webui", "index.html")
page_out = os.path.join(data_dir, "index.html.gz")
if not os.path.exists(page_src):
    raise SystemExit("pre_build_web: missing webui/index.html, cannot build page")
with open(page_src, "rb") as f:
    raw = f.read()
if not raw:
    raise SystemExit("pre_build_web: webui/index.html is empty, cannot build page")
# mtime=0: reproducible output (same page -> same .gz bytes), which
# also makes the incremental skip below a plain byte comparison.
compressed = gzip.compress(raw, 9, mtime=0)
existing = None
if os.path.isfile(page_out):
    with open(page_out, "rb") as f:
        existing = f.read()
if existing != compressed:
    # Atomic write via temp file + rename in the same directory, so
    # an interrupted build never leaves a truncated .gz for uploadfs.
    tmp_out = page_out + ".tmp"
    try:
        with open(tmp_out, "wb") as f:
            f.write(compressed)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp_out, page_out)
    finally:
        if os.path.exists(tmp_out):
            os.remove(tmp_out)
require_nonempty(page_out, "index.html.gz")
# stale uncompressed page must not linger in the SPIFFS image
stale = os.path.join(data_dir, "index.html")
if os.path.exists(stale):
    os.remove(stale)
# print a page fingerprint so the build log proves which page
# version went into the filesystem image
# Guards: warn if src is newer than the minified page (forgot to
# minify -> would silently flash the old page), and check the SPIFFS
# payload fits the 2MB partition with room for config.yaml.
src_page = os.path.join(root, "webui", "index.src.html")
if os.path.isfile(src_page) and os.path.getmtime(src_page) > os.path.getmtime(page_src) + 5:
    print("pre_build_web: WARNING index.src.html is newer than index.html; "
          "minify before uploadfs or the old page will be flashed")
font_size = os.path.getsize(font_out)
total = font_size + len(compressed)
print("pre_build_web: font.bin.gz %d B + index.html.gz %d B = %d B"
      % (font_size, len(compressed), total))
if total > 1900000:
    raise SystemExit("pre_build_web: SPIFFS payload %d B exceeds 2MB partition budget" % total)
for name in sorted(os.listdir(data_dir)):
    if name not in ("font.bin.gz", "index.html.gz", "config.yaml"):
        print("pre_build_web: WARNING unexpected file in data/: %s" % name)
print("pre_build_web: font.bin.gz + index.html.gz ready "
      "(page %d B, md5 %s)" % (len(raw), hashlib.md5(raw).hexdigest()[:10]))
