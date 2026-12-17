# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: 2026 Huang Rui <vowstar@gmail.com>

"""Apply the pinned SFTP ownership fix without changing the source tree."""

import hashlib
import pathlib
import re
import sys

source, patch, destination = map(pathlib.Path, sys.argv[1:])
original = source.read_bytes().replace(b"\r\n", b"\n")
if hashlib.sha256(original).hexdigest() != "11dd776e691b9d55798a867f748a46f3effcbeb33714d829cd91e9c9bf75bed5":
    sys.exit("libssh2 SFTP source changed: review its ownership fix")
lines = original.decode().splitlines(keepends=True)
output = []
position = 0
for line in patch.read_text().splitlines(keepends=True):
    if line.startswith(("--- ", "+++ ")):
        continue
    if line.startswith("@@ "):
        match = re.fullmatch(r"@@ -(\d+)(?:,\d+)? \+\d+(?:,\d+)? @@[^\n]*\n", line)
        if not match:
            sys.exit("Invalid SFTP patch hunk")
        start = int(match[1]) - 1
        if start < position or start > len(lines):
            sys.exit("Invalid SFTP patch range")
        output.extend(lines[position:start])
        position = start
    elif line.startswith((" ", "-", "+")):
        if line[0] != "+":
            if position >= len(lines) or lines[position] != line[1:]:
                sys.exit("SFTP patch context changed")
            position += 1
        if line[0] != "-":
            output.append(line[1:])
    else:
        sys.exit("Invalid SFTP patch line")
output.extend(lines[position:])
result = "".join(output).encode()
if hashlib.sha256(result).hexdigest() != "079fac2e87f03748ce36546499ebd9b339e3ddb89a0fa0aaa2d8dbd86fddad94":
    sys.exit("SFTP ownership fix digest mismatch")
destination.parent.mkdir(parents=True, exist_ok=True)
if not destination.exists() or destination.read_bytes() != result:
    destination.write_bytes(result)
