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

# builtin font
font_out = os.path.join(data_dir, "font.bin.gz")
subprocess.check_call([sys.executable,
                       os.path.join(root, "tools", "build_builtin_font.py")])

# web page gzip: webui/index.html (minified) is the single source.
# Runs on pio run/upload/uploadfs (pre: extra script), so the
# SPIFFS image always carries the page from the current checkout.
page_src = os.path.join(root, "webui", "index.html")
page_out = os.path.join(data_dir, "index.html.gz")
if not os.path.exists(page_src):
    raise SystemExit("pre_build_web: missing webui/index.html, cannot build page")
with open(page_src, "rb") as f:
    raw = f.read()
with open(page_out, "wb") as f:
    f.write(gzip.compress(raw, 9))
# stale uncompressed page must not linger in the SPIFFS image
stale = os.path.join(data_dir, "index.html")
if os.path.exists(stale):
    os.remove(stale)
# print a page fingerprint so the build log proves which page
# version went into the filesystem image
print("pre_build_web: font.bin.gz + index.html.gz ready "
      "(page %d B, md5 %s)" % (len(raw), hashlib.md5(raw).hexdigest()[:10]))
