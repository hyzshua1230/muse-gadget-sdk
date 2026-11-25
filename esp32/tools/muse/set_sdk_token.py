#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Provision a built Muse gadget from a local ESP-IDF sdkconfig."""

import argparse
from contextlib import nullcontext
from pathlib import Path
import re
import time

import serial


def read_token(path):
    config = path.read_text(encoding="utf-8-sig")
    values = re.findall(r'^CONFIG_GADGET_SDK_TOKEN="([^"\r\n]*)"$', config, re.MULTILINE)
    if len(values) != 1 or not re.fullmatch(r"mgst_[A-Za-z0-9_-]{42}[AEIMQUYcgkosw048]", values[0]):
        raise ValueError("sdkconfig does not contain one valid Muse SDK token")
    return values[0]


def open_port(name):
    port = serial.Serial(port=None, baudrate=115200, timeout=0.25, write_timeout=3)
    port.dtr = False
    port.rts = False
    port.port = name
    port.open()
    return port


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdkconfig", type=Path, help="local configuration containing CONFIG_GADGET_SDK_TOKEN")
    parser.add_argument("--port", required=True, help="serial port with console input")
    parser.add_argument("--reply-port", help="serial port with console output, defaults to --port")
    args = parser.parse_args()

    try:
        token = read_token(args.sdkconfig)
        with open_port(args.port) as tx:
            reply_port = args.reply_port or args.port
            reply = nullcontext(tx) if reply_port == args.port else open_port(reply_port)
            with reply as rx:
                rx.reset_input_buffer()
                tx.write(f">sdk_token={token}\n".encode("ascii"))
                tx.flush()
                deadline = time.monotonic() + 8
                while time.monotonic() < deadline:
                    line = rx.readline().strip()
                    if line == b"@sdk_token ok":
                        print("SDK token saved. The gadget is restarting.")
                        return 0
                    if line.startswith(b"@sdk_token error"):
                        parser.exit(1, "The gadget rejected or could not store the SDK token.\n")
    except ValueError as error:
        parser.exit(1, f"{error}\n")
    except OSError:
        parser.exit(1, "Could not read the config or communicate with the serial port.\n")
    parser.exit(1, "No token acknowledgment received. Check the gadget before retrying.\n")


if __name__ == "__main__":
    raise SystemExit(main())
