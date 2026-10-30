#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.10"
# dependencies = ["mcp>=1.2,<2"]
# ///
"""End-to-end: speak MCP over stdio to atari800_mcp.py and drive a real emulator."""
import asyncio, json, sys
from pathlib import Path
from mcp import ClientSession, StdioServerParameters
from mcp.client.stdio import stdio_client

HERE = Path(__file__).resolve().parent
fails = 0
def chk(d, got, want):
    global fails
    ok = got == want; fails += not ok
    print(f"[{'PASS' if ok else 'FAIL'}] {d}: {got!r}" + ("" if ok else f" (want {want!r})"))

async def main():
    p = StdioServerParameters(command="uv", args=["run", "--script", str(HERE / "atari800_mcp.py")])
    async with stdio_client(p) as (r, w):
        async with ClientSession(r, w) as s:
            await s.initialize()
            async def call(name, **a):
                res = await s.call_tool(name, a)
                if res.isError:
                    return "ERROR: " + res.content[0].text
                t = res.content[0].text
                return json.loads(t) if t.lstrip().startswith("{") else t
            tools = sorted(t.name for t in (await s.list_tools()).tools)
            print("tools:", len(tools), tools)
            chk("tool count", len(tools), 16)
            print(await call("atari800_launch", pause_at_start=True))
            await asyncio.sleep(0.3)
            await call("atari800_poke", address=0xD40E, data=[0])        # NMI off
            await call("atari800_set_register", register="P", value="34")
            r1 = await call("atari800_assemble_and_run", address="2000",
                            hex_code="A9 05 8D 00 06 E8 4C 00 20", steps=2)
            chk("2 steps PC", r1["PC"], "2005")
            chk("mem $0600", await call("atari800_peek", address="600"), "05")
            await call("atari800_breakpoint", action="add", address="2005")
            await call("atari800_run")
            await asyncio.sleep(0.4)
            r2 = await call("atari800_registers")
            chk("bp hit PC", r2["PC"], "2005")
            print(await call("atari800_hexdump", address=0x2000, length=16))
            chk("bad machine rejected", str(await call("atari800_launch", machine="c64")).startswith("ERROR"), True)
            print(await call("atari800_quit"))
            st = await call("atari800_status")
            chk("not running after quit", st["running"], False)
    print("FAILURES:", fails); sys.exit(1 if fails else 0)
asyncio.run(main())
