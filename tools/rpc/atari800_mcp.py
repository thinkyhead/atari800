#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp>=1.2,<2"]
# ///
"""MCP server giving agents direct control of a headless atari800 (-rpc build).

Run:  uv run --script tools/rpc/atari800_mcp.py        (stdio transport)

Env:
  ATARI800_RPC_BIN   path to the RPC-enabled atari800 (default: ../../src/atari800)
  ATARI800_RPC_SOCK  control socket path (default: /tmp/atari800_mcp.sock)

Addresses/values accept ints or hex strings ("0x600", "$600", "600" = hex).
Frame/step counts are decimal.  The server owns at most one emulator process.
"""
import os
import socket
import subprocess
import time
from pathlib import Path

from mcp.server.fastmcp import FastMCP, Image

import sys
sys.path.insert(0, str(Path(__file__).resolve().parent))
from a8png import indexed_png

HERE = Path(__file__).resolve().parent
BIN = os.environ.get("ATARI800_RPC_BIN", str(HERE.parent.parent / "src" / "atari800"))
SOCK = os.environ.get("ATARI800_RPC_SOCK", "/tmp/atari800_mcp.sock")

mcp = FastMCP("atari800")
_proc: subprocess.Popen | None = None


# ---------------------------------------------------------------- transport
def _hex(v) -> str:
    """int or '0x..'/'$..'/bare-hex string -> bare hex digits for the wire."""
    if isinstance(v, int):
        return "%X" % v
    s = str(v).strip().lower().removeprefix("0x").removeprefix("$")
    int(s, 16)  # validate
    return s


def _rpc(line: str, timeout: float = 10.0) -> tuple[str, bytes]:
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    try:
        s.connect(SOCK)
    except (FileNotFoundError, ConnectionRefusedError):
        raise RuntimeError("no emulator running - call atari800_launch first")
    try:
        s.sendall(line.encode() + b"\n")
        buf = b""

        def readline():
            nonlocal buf
            while b"\n" not in buf:
                chunk = s.recv(65536)
                if not chunk:
                    raise EOFError("socket closed")
                buf += chunk
            ln, buf = buf.split(b"\n", 1)
            return ln.decode()

        status = readline()
        n = int(readline())
        body = buf[:n]
        buf = buf[n:]
        while len(body) < n:
            chunk = s.recv(n - len(body))
            if not chunk:
                raise EOFError("socket closed mid-body")
            body += chunk
        return status, body
    finally:
        s.close()


def _ok(line: str) -> bytes:
    status, body = _rpc(line)
    if not status.startswith("ok"):
        raise RuntimeError(f"{line!r}: {body.decode(errors='replace')}")
    return body


def _regs() -> dict:
    parts = _ok("regs").decode().split()
    d = {p.split("=")[0]: p.split("=")[1] for p in parts[:6]}
    d["flags"] = parts[6] if len(parts) > 6 else ""
    return d


def _settle(seconds: float = 0.25):
    time.sleep(seconds)


# ---------------------------------------------------------------- lifecycle
@mcp.tool()
def atari800_launch(
    program: str = "",
    machine: str = "xl",
    basic: bool = False,
    turbo: bool = True,
    pause_at_start: bool = False,
    extra_args: list[str] | None = None,
) -> str:
    """Start a headless atari800 under agent control (replaces any running one).

    program: optional XEX/COM/BAS/ATR path to run. machine: atari | xl | xe | 5200.
    Uses the user's ~/.atari800.cfg for ROM paths. SDL dummy video/audio drivers.
    """
    global _proc
    atari800_quit()
    if not os.path.exists(BIN):
        raise RuntimeError(f"emulator binary not found: {BIN}")
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    flags = {"atari": "-atari", "xl": "-xl", "xe": "-xe", "5200": "-5200"}
    if machine not in flags:
        raise ValueError(f"machine must be one of {sorted(flags)}")
    cmd = [BIN, flags[machine], "-basic" if basic else "-nobasic", "-rpc", SOCK]
    if turbo:
        cmd.append("-turbo")
    if program:
        cmd += ["-run", os.path.expanduser(program)]
    cmd += extra_args or []
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    _proc = subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL, start_new_session=True)
    deadline = time.time() + 15
    while time.time() < deadline:
        if _proc.poll() is not None:
            raise RuntimeError(f"emulator exited immediately (rc={_proc.returncode})")
        try:
            if _ok("ping") == b"pong":
                break
        except Exception:
            time.sleep(0.2)
    else:
        raise RuntimeError("emulator did not open its control socket in 15s")
    if pause_at_start:
        _ok("pause")
    return f"launched pid {_proc.pid}: {' '.join(cmd)}"


@mcp.tool()
def atari800_quit() -> str:
    """Stop the emulator (if running) and remove its socket."""
    global _proc
    msg = "not running"
    if os.path.exists(SOCK):
        try:
            _rpc("quit", timeout=3)
            msg = "quit sent"
            # the emulator unlinks the socket as it exits; wait so it cannot
            # delete the socket of a freshly launched successor
            for _ in range(40):
                if not os.path.exists(SOCK):
                    break
                time.sleep(0.1)
        except Exception:
            pass
    if _proc is not None:
        try:
            _proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            _proc.kill()  # emulator ignores SIGTERM
            _proc.wait()
            msg = "killed"
        _proc = None
    if os.path.exists(SOCK):
        os.unlink(SOCK)
    return msg


@mcp.tool()
def atari800_status() -> dict:
    """Is the emulator alive, and where is the CPU?"""
    alive = _proc is not None and _proc.poll() is None
    out = {"running": alive, "socket": SOCK, "binary": BIN}
    if alive:
        out["regs"] = _regs()
    return out


# ---------------------------------------------------------------- execution
@mcp.tool()
def atari800_pause() -> dict:
    """Freeze the machine and return the registers (exact PC; A/X/Y/S as of the last CPU slice)."""
    _ok("pause")
    _settle()
    return _regs()


@mcp.tool()
def atari800_run(frames: int = 0) -> dict:
    """Resume execution. frames=0 runs freely until paused or a breakpoint hits;
    frames>0 runs that many video frames (1/60 s each) then pauses.
    Returns registers after a short settle - call atari800_pause for exact state."""
    _ok("run" if frames <= 0 else f"run {_hex(frames)}")
    _settle(0.3 if frames <= 0 else max(0.3, frames / 60 * 0.25))
    return _regs()


@mcp.tool()
def atari800_step(instructions: int = 1) -> dict:
    """Execute N 6502 instructions then pause; returns registers.
    NOTE: with NMI enabled (NMIEN $D40E) a vertical-blank/DLI interrupt can be
    taken instead of the next instruction, as on real hardware."""
    _ok(f"step {_hex(max(1, instructions))}")
    _settle()
    return _regs()


@mcp.tool()
def atari800_registers() -> dict:
    """Read A, X, Y, S, P, PC and flag string."""
    return _regs()


@mcp.tool()
def atari800_set_register(register: str, value: int | str) -> dict:
    """Write a CPU register (A, X, Y, S, P or PC). Pause first for it to stick."""
    _ok(f"setreg {register.upper()} {_hex(value)}")
    return _regs()


@mcp.tool()
def atari800_breakpoint(action: str = "list", address: int | str = "") -> str:
    """Manage PC breakpoints. action: list | add | remove | clear."""
    if action == "list":
        return _ok("bp").decode()
    if action == "clear":
        return _ok("bp clear").decode()
    if action == "add":
        return _ok(f"bp {_hex(address)}").decode()
    if action == "remove":
        return _ok(f"bp {_hex(address)} clear").decode()
    raise ValueError("action must be list|add|remove|clear")


@mcp.tool()
def atari800_reset(kind: str = "cold") -> str:
    """Reset the machine: cold (power cycle) or warm (RESET key)."""
    return _ok(f"reset {kind}").decode()


# ---------------------------------------------------------------- memory
@mcp.tool()
def atari800_peek(address: int | str, length: int = 1) -> str:
    """Read memory as hex bytes (CPU view, side-effect-free for hardware regs)."""
    return _ok(f"peek {_hex(address)} {_hex(length)}").decode()


@mcp.tool()
def atari800_hexdump(address: int | str, length: int = 256) -> str:
    """Hexdump with addresses and ATASCII-ish ASCII column (max 4096 bytes)."""
    length = min(length, 4096)
    addr = int(_hex(address), 16)
    _, raw = _rpc(f"dump {_hex(addr)} {_hex(length)}")
    rows = []
    for i in range(0, len(raw), 16):
        chunk = raw[i:i + 16]
        hx = " ".join(f"{b:02X}" for b in chunk)
        asc = "".join(chr(b & 0x7F) if 32 <= (b & 0x7F) < 127 else "." for b in chunk)
        rows.append(f"{(addr + i) & 0xFFFF:04X}: {hx:<47}  {asc}")
    return "\n".join(rows)


@mcp.tool()
def atari800_poke(address: int | str, data: list[int] | str) -> str:
    """Write bytes at address. data: list of ints (0-255) or a hex string like 'A9 05 8D 00 06'."""
    if isinstance(data, str):
        data = [int(t, 16) for t in data.replace(",", " ").split()]
    if not data:
        raise ValueError("no data")
    return _ok(f"poke {_hex(address)} " + " ".join("%02X" % (b & 0xFF) for b in data)).decode()


@mcp.tool()
def atari800_fill(address: int | str, length: int, value: int = 0) -> str:
    """Fill a memory range with a byte value."""
    return _ok(f"fill {_hex(address)} {_hex(length)} {_hex(value & 0xFF)}").decode()


@mcp.tool()
def atari800_load_bytes(address: int | str, path: str) -> str:
    """Load a raw binary file from the host into memory at address (chunked pokes)."""
    data = Path(os.path.expanduser(path)).read_bytes()
    addr = int(_hex(address), 16)
    for i in range(0, len(data), 64):
        chunk = data[i:i + 64]
        _ok(f"poke {_hex(addr + i)} " + " ".join("%02X" % b for b in chunk))
    return f"wrote {len(data)} bytes at {addr:04X}"


@mcp.tool()
def atari800_assemble_and_run(address: int | str, hex_code: str, steps: int = 0) -> dict:
    """Poke machine code at address, point PC at it, then step `steps` instructions
    (0 = just position the PC while paused). Handy for testing snippets."""
    _ok("pause")
    _settle()
    atari800_poke(address, hex_code)
    _ok(f"setpc {_hex(address)}")
    return atari800_step(steps) if steps > 0 else _regs()


# ---------------------------------------------------------------- screen & input
@mcp.tool()
def atari800_screenshot(scale: int = 2, full: bool = False) -> Image:
    """Capture the current Atari screen as a PNG image (336x240 visible area x scale)."""
    status, pixels = _rpc("screen full" if full else "screen", timeout=20)
    if not status.startswith("ok"):
        raise RuntimeError(pixels.decode(errors="replace"))
    w, h = (int(x) for x in status.split()[1:3])
    _, pal = _rpc("palette")
    return Image(data=indexed_png(pixels, w, h, pal, max(1, min(scale, 6))), format="png")


@mcp.tool()
def atari800_type_text(text: str) -> str:
    """Type text on the Atari keyboard (queued; it advances only while the machine runs,
    so follow with atari800_run(frames=...)). Newlines press RETURN. ~5 frames per character."""
    return _ok("type " + text.replace("\n", "\\n").replace("\r", "")).decode()


@mcp.tool()
def atari800_press_key(code: int | str, frames: int = 4) -> str:
    """Press a raw Atari key code (hex, see akey.h; e.g. 1C=ESC, 0C=RETURN, 8E=UP with CTRL)."""
    return _ok(f"key {_hex(code)} {_hex(max(1, frames))}").decode()


@mcp.tool()
def atari800_joystick(port: int = 0, direction: str = "c", fire: bool = False) -> str:
    """Hold a joystick state until changed. direction: c u d l r ul ur ll lr, or 'off' to release."""
    return _ok(f"joy {port} {direction} {1 if fire else 0}").decode()


@mcp.tool()
def atari800_console(keys: list[str] | None = None) -> str:
    """Hold console keys (start, select, option) until changed; empty/None releases all."""
    return _ok("consol " + (" ".join(keys) if keys else "none")).decode()


@mcp.tool()
def atari800_load_program(path: str) -> str:
    """Boot/run a host file (XEX, COM, BAS, ATR, CAR...) with a cold start."""
    return _ok("load " + os.path.expanduser(path)).decode()


@mcp.tool()
def atari800_save_state(path: str) -> str:
    """Save the full machine state to a file."""
    return _ok("savestate " + os.path.expanduser(path)).decode()


@mcp.tool()
def atari800_load_state(path: str) -> str:
    """Restore a machine state saved with atari800_save_state."""
    return _ok("loadstate " + os.path.expanduser(path)).decode()


@mcp.tool()
def atari800_state() -> dict:
    """Is the machine running or paused, and why did it last stop?
    reason: pause | step | breakpoint | runcount | none (running). Poll this after
    atari800_run to learn that a breakpoint was hit."""
    parts = _ok("state").decode().split()
    d = {"state": parts[0]}
    for p in parts[1:]:
        k, _, v = p.partition("=")
        d[k] = int(v) if k == "frame" else v
    return d


@mcp.tool()
def atari800_disassemble(address: int | str, count: int = 12) -> str:
    """Disassemble `count` instructions starting at address, using the emulator's own
    disassembler (includes OS labels). One instruction per line."""
    return _ok(f"disasm {_hex(address)} {_hex(max(1, min(count, 256)))}").decode()


if __name__ == "__main__":
    mcp.run()
