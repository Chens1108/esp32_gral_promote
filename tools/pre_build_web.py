# PlatformIO pre script: generate SPIFFS payloads that cannot be
# stored as text in git (binary .gz):
#   Grbl_Esp32/data/font.bin.gz   (builtin font, from fontdata/)
#   Grbl_Esp32/data/index.html.gz (minified web page, from webui/)
# Runs automatically on pio run / upload / uploadfs.
Import("env")
import gzip, os, subprocess, sys

root = env["PROJECT_DIR"]
data_dir = os.path.join(root, "Grbl_Esp32", "data")
os.makedirs(data_dir, exist_ok=True)

# builtin font
font_out = os.path.join(data_dir, "font.bin.gz")
subprocess.check_call([sys.executable,
                       os.path.join(root, "tools", "build_builtin_font.py")])

# web page gzip
page_src = os.path.join(root, "webui", "index.html")
page_out = os.path.join(data_dir, "index.html.gz")
with open(page_src, "rb") as f:
    raw = f.read()
with open(page_out, "wb") as f:
    f.write(gzip.compress(raw, 9))
# stale uncompressed page would shadow the .gz in firmware
stale = os.path.join(data_dir, "index.html")
if os.path.exists(stale):
    os.remove(stale)
print("pre_build_web: font.bin.gz + index.html.gz ready")
