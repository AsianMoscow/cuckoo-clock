# PlatformIO loads the local, git-ignored Wi-Fi file via extra_configs.
Import("env")

import json
from pathlib import Path

config = env.GetProjectConfig()
header = Path(env.subst("$PROJECT_DIR")) / "include" / "wifi_config.generated.h"
content = (
    "#pragma once\n"
    "#define WIFI_SSID " + json.dumps(config.get("wifi", "ssid")) + "\n"
    "#define WIFI_PASSWORD " + json.dumps(config.get("wifi", "password")) + "\n"
)
header.parent.mkdir(parents=True, exist_ok=True)
if not header.exists() or header.read_text(encoding="utf-8") != content:
    header.write_text(content, encoding="utf-8")
