"""Configure upstream STA Wi-Fi on ESP32-S3 over USB serial without rebuilding or exposing passwords."""

from __future__ import annotations

import argparse
import getpass
import re
import sys
import time

ANSI_RE = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")
WIFI_INFO_RE = re.compile(
    r"WIFI_INFO\s+ap_ip=(\S+)\s+sta_state=(\S+)\s+sta_ip=(\S+)\s+ap_ssid=(.*?)\tsta_ssid=(.*)$"
)
ESP_USB_KEYWORDS = ("esp32", "jtag", "usb serial", "cp210", "ch340", "ch343", "silicon labs", "wch")


def escape_console_arg(value: str) -> str:
    """Quote an argument for ESP-IDF esp_console_split_argv()."""
    if any(ch in value for ch in ("\r", "\n")):
        raise ValueError("SSID/mật khẩu không được chứa ký tự xuống dòng.")
    escaped = value.replace("\\", "\\\\").replace('"', '\\"')
    return f'"{escaped}"'


def parse_wifi_info(line: str) -> dict[str, str] | None:
    clean = ANSI_RE.sub("", line).strip()
    m = WIFI_INFO_RE.search(clean)
    if not m:
        return None
    return {
        "ap_ip": m.group(1),
        "sta_state": m.group(2),
        "sta_ip": "" if m.group(3) == "-" else m.group(3),
        "ap_ssid": m.group(4),
        "sta_ssid": "" if m.group(5) == "-" else m.group(5),
    }


def detect_esp_port() -> str | None:
    import serial.tools.list_ports

    ports = list(serial.tools.list_ports.comports())
    if not ports:
        return None
    for p in ports:
        desc = f"{p.description} {p.manufacturer or ''} {p.hwid}".lower()
        if any(kw in desc for kw in ESP_USB_KEYWORDS) or p.vid in (0x303A, 0x10C4, 0x1A86):
            return p.device
    return ports[0].device if len(ports) == 1 else None


def read_lines_until(ser, timeout_s: float, predicate) -> tuple[str | None, list[str]]:
    deadline = time.monotonic() + timeout_s
    seen: list[str] = []
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        line = ANSI_RE.sub("", raw.decode("utf-8", errors="replace")).strip()
        if not line:
            continue
        seen.append(line)
        if predicate(line):
            return line, seen
    return None, seen


def send_cmd(ser, cmd_line: str) -> None:
    ser.reset_input_buffer()
    ser.write(b"\r\n")
    ser.flush()
    time.sleep(0.1)
    ser.reset_input_buffer()
    ser.write((cmd_line + "\r\n").encode("utf-8"))
    ser.flush()


def query_info(ser, timeout_s: float = 2.5) -> dict[str, str] | None:
    send_cmd(ser, "wifi-info")
    hit, _ = read_lines_until(ser, timeout_s, lambda s: "WIFI_INFO " in s)
    return parse_wifi_info(hit) if hit else None


def print_status(info: dict[str, str]) -> None:
    print(f"SoftAP dự phòng : {info['ap_ssid']} -> http://{info['ap_ip']}")
    st = info["sta_state"]
    if st == "ok" and info["sta_ip"]:
        print(f"Wi-Fi ngoài (STA): ĐÃ KẾT NỐI '{info['sta_ssid']}' -> http://{info['sta_ip']}")
    elif st == "conn":
        print(f"Wi-Fi ngoài (STA): đang kết nối '{info['sta_ssid']}'...")
    elif st == "fail":
        print(f"Wi-Fi ngoài (STA): không nối được '{info['sta_ssid']}' (kiểm tra băng tần 2.4 GHz / mật khẩu)")
    else:
        print("Wi-Fi ngoài (STA): chưa cài")


def run_self_test() -> None:
    assert escape_console_arg("My WiFi") == '"My WiFi"'
    assert escape_console_arg('a"b\\c') == '"a\\"b\\\\c"'
    sample = "\x1b[0mWIFI_INFO ap_ip=192.168.4.1 sta_state=ok sta_ip=192.168.1.42 ap_ssid=HandSign-ESP32\tsta_ssid=Nha Toi 2.4G"
    parsed = parse_wifi_info(sample)
    assert parsed == {
        "ap_ip": "192.168.4.1",
        "sta_state": "ok",
        "sta_ip": "192.168.1.42",
        "ap_ssid": "HandSign-ESP32",
        "sta_ssid": "Nha Toi 2.4G",
    }, parsed
    print("set_wifi.py self-test passed")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--port", help="Cổng COM của ESP32-S3 (mặc định tự tìm)")
    ap.add_argument("--baud", type=int, default=115200, help="Baudrate serial (mặc định 115200)")
    ap.add_argument("--info", action="store_true", help="Chỉ xem trạng thái Wi-Fi hiện tại")
    ap.add_argument("--clear", action="store_true", help="Xóa Wi-Fi ngoài đã lưu trong NVS")
    ap.add_argument("--wait", type=float, default=16.0, help="Thời gian chờ lấy IP STA (giây)")
    ap.add_argument("--self-test", action="store_true", help="Chạy kiểm thử tự động nội bộ")
    args = ap.parse_args()

    if args.self_test:
        run_self_test()
        return 0

    try:
        import serial
    except ImportError:
        print("Thiếu pyserial. Hãy chạy qua .\\dev.ps1 wifi (tự dùng Python của ESP-IDF).", file=sys.stderr)
        return 2

    port = args.port or detect_esp_port()
    if not port:
        import serial.tools.list_ports
        avail = ", ".join(p.device for p in serial.tools.list_ports.comports()) or "không có cổng nào"
        print(f"Không tự nhận diện được cổng ESP32-S3 ({avail}). Truyền --port COMx.", file=sys.stderr)
        return 1

    print(f"Đang nối serial tới {port} ({args.baud} baud)...")
    try:
        ser = serial.Serial(port, args.baud, timeout=0.25)
    except Exception as exc:
        print(f"Không mở được {port}: {exc} (hãy đóng idf.py monitor nếu đang mở).", file=sys.stderr)
        return 1

    try:
        if args.info:
            info = query_info(ser)
            if not info:
                print("Không nhận được phản hồi wifi-info từ board (kiểm tra firmware đã nạp bản mới chưa).", file=sys.stderr)
                return 1
            print_status(info)
            return 0

        if args.clear:
            send_cmd(ser, "wifi-clear")
            hit, _ = read_lines_until(ser, 3.0, lambda s: "WIFI_OK" in s or "WIFI_ERR" in s)
            if not hit or "WIFI_ERR" in hit:
                print(f"Xóa Wi-Fi thất bại: {hit or 'hết thời gian chờ'}", file=sys.stderr)
                return 1
            print("Đã xóa Wi-Fi ngoài khỏi NVS. SoftAP dự phòng vẫn hoạt động tại http://192.168.4.1")
            return 0

        ssid = input("Tên Wi-Fi 2.4 GHz (SSID): ").strip()
        if not ssid or len(ssid.encode("utf-8")) > 32:
            print("SSID phải từ 1..32 byte.", file=sys.stderr)
            return 1
        password = getpass.getpass("Mật khẩu Wi-Fi (ẩn ký tự, Enter nếu mạng mở): ")
        if password and not (8 <= len(password.encode("utf-8")) <= 63):
            print("Mật khẩu WPA2 phải từ 8..63 ký tự (hoặc để trống nếu mạng mở).", file=sys.stderr)
            return 1

        cmd = f"wifi-set {escape_console_arg(ssid)}"
        if password:
            cmd += f" {escape_console_arg(password)}"
        send_cmd(ser, cmd)
        cmd = ""  # drop secret reference immediately
        password = ""

        hit, _ = read_lines_until(ser, 3.0, lambda s: "WIFI_OK" in s or "WIFI_ERR" in s)
        if not hit or "WIFI_ERR" in hit:
            print(f"Board từ chối cấu hình Wi-Fi: {hit or 'không phản hồi (kiểm tra firmware)'}", file=sys.stderr)
            return 1

        print(f"Đã lưu '{ssid}' vào NVS. Đang chờ nhận IP (tối đa {int(args.wait)}s)...")
        deadline = time.monotonic() + args.wait
        last_info = None
        while time.monotonic() < deadline:
            time.sleep(1.5)
            info = query_info(ser, timeout_s=1.5)
            if info:
                last_info = info
                if info["sta_state"] == "ok" and info["sta_ip"]:
                    print_status(info)
                    return 0
                if info["sta_state"] == "fail":
                    print_status(info)
                    return 1
        if last_info:
            print_status(last_info)
        else:
            print("Đã gửi cấu hình nhưng chưa thấy IP kịp; chạy .\\dev.ps1 wifi -Info sau vài giây để kiểm tra.")
        return 0
    finally:
        ser.close()


if __name__ == "__main__":
    sys.exit(main())
