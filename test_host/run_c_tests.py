"""Run the host C tests with GCC or Clang and keep build files out of the repo."""

import argparse
import json
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default="cc", help="C compiler executable")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]

    with TemporaryDirectory(prefix="handsign-host-") as temp:
        work = Path(temp)
        (work / "freertos").mkdir()
        # The HTTP and RTOS shims are defined in test_eval_log.c.
        for header in (
            "esp_err.h", "esp_app_desc.h", "esp_heap_caps.h", "esp_log.h",
            "esp_random.h", "esp_check.h", "esp_timer.h", "esp_http_server.h",
            "sdkconfig.h", "freertos/FreeRTOS.h", "freertos/semphr.h", "freertos/task.h",
        ):
            (work / header).touch()
        # Compile the production JSON string helper without the ESP-IDF web server.
        web_ui = (root / "components/web_ui/web_ui.c").read_text(encoding="utf-8")
        signature = "void web_ui_json_str("
        helper = web_ui.split(signature, 1)[1].split("\n}", 1)[0]
        (work / "web_ui.h").write_text(signature + helper + "\n}\n", encoding="utf-8")

        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror"]
        if os.name == "nt":
            # Match the compiler's printf attribute to MinGW's native CRT formats.
            flags.append("-D__USE_MINGW_ANSI_STDIO=0")

        for test, sources, extra_inc in (
            ("eval_log", [], []),
            ("sign_filter", ["app/src/sign_filter.c"], []),
            ("gray_reduce", ["app/src/gray_reduce.c"], []),
            ("app_text", ["app/src/app_text.c"], []),
            ("web_ui", [], ["-I", "components/web_ui/include"]),
        ):
            binary = work / f"test_{test}.exe"
            inc_args = [*extra_inc, "-I", str(work), "-I", "app/inc"]
            subprocess.run(
                [args.cc, *flags, *inc_args,
                 f"test_host/test_{test}.c", *sources, "-lm", "-o", str(binary)],
                cwd=root, check=True,
            )
            if test == "eval_log":
                result = subprocess.run([str(binary)], cwd=work, check=True, stdout=subprocess.PIPE, text=True)
                lines = result.stdout.splitlines()
                assert len(lines) == 4, f"unexpected eval_log output lines: {len(lines)}"
                info = json.loads(lines[0])
                assert info["fw"] == 'host"\\test'
                assert info["built"] == '2026"-12-08 00:00\\00'
                assert info["labels"] == ['A"\\']
                c_meta = json.loads(lines[1])
                c_frames = json.loads(lines[2])
                assert c_meta["boot"] == "13572468" and len(c_frames["frames"]) == 2
                fixture_path = work / "c_eval_fixture.json"
                fixture_path.write_text(
                    json.dumps({"meta_raw": lines[1], "frames_raw": lines[2]}),
                    encoding="utf-8",
                )
                subprocess.run(
                    ["node", str(root / "test_host/test_eval.js"), "--c-fixture", str(fixture_path)],
                    cwd=root, check=True,
                )
                print(lines[3], flush=True)
            else:
                subprocess.run([str(binary)], cwd=work, check=True)


if __name__ == "__main__":
    main()
