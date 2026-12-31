"""Regenerate the embedded monitor page reproducibly from webui/monitor.html."""
import gzip
from pathlib import Path
src=Path("webui/monitor.html").read_bytes()
data=gzip.compress(src, mtime=0)
rows=["  "+", ".join(f"0x{x:02x}" for x in data[i:i+12])+"," for i in range(0,len(data),12)]
Path("include/MonitorUI_gz.h").write_text("#pragma once\n#include <Arduino.h>\nstatic const uint8_t MONITOR_UI_GZ[] PROGMEM = {\n"+"\n".join(rows)+"\n};\nstatic const size_t MONITOR_UI_GZ_LEN=sizeof(MONITOR_UI_GZ);\n")
