"""Send Tasmota console commands over the USB serial port and print the replies.

Usage (PowerShell):
  & "$env:USERPROFILE\\.platformio\\penv\\Scripts\\python.exe" tools\\tasmota_serial.py COM3 "Status 0" "EspNow"
  & "$env:USERPROFILE\\.platformio\\penv\\Scripts\\python.exe" tools\\tasmota_serial.py COM3 '@tools\\cfg_gateway.txt'

Each argument is one Tasmota command; an argument starting with '@' is a text file with one command
per line (blank lines and lines starting with '#' are skipped). Use a file for commands that contain
double quotes, because Windows PowerShell 5.1 strips them from program arguments.
The board must be running normally (not in download mode).
DTR/RTS are kept low so opening the port does not reset the ESP32-S3.
"""
import sys
import time

import serial


def main() -> int:
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    port = sys.argv[1]
    commands = []
    for arg in sys.argv[2:]:
        if arg.startswith("@"):
            with open(arg[1:], encoding="utf-8") as f:
                for line in f:
                    line = line.strip()
                    if line and not line.startswith("#"):
                        commands.append(line)
        else:
            commands.append(arg)
    ser = serial.Serial()
    ser.port = port
    ser.baudrate = 115200
    ser.timeout = 0.2
    ser.dtr = False
    ser.rts = False
    ser.open()
    try:
        time.sleep(0.3)
        ser.reset_input_buffer()
        for cmd in commands:
            print(f">>> {cmd}")
            ser.write((cmd + "\n").encode("utf-8"))
            ser.flush()
            end = time.time() + 2.5
            while time.time() < end:
                line = ser.readline()
                if line:
                    print(line.decode("utf-8", errors="replace").rstrip())
    finally:
        ser.close()
    return 0


if __name__ == "__main__":
    sys.exit(main())
