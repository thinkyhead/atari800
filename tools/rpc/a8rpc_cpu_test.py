import sys, time, subprocess, os
sys.path.insert(0, os.path.dirname(__file__))
from a8rpc_smoke import RPCClient
c = RPCClient(sys.argv[1]); fails = 0
def chk(d, got, want):
    global fails
    ok = got == want; fails += (not ok)
    print(f"[{'PASS' if ok else 'FAIL'}] {d}: got {got!r}" + ("" if ok else f" want {want!r}"))
def regs():
    return dict(t.split('=') for t in c.ok("regs").decode().split()[:6])
c.ok("pause"); time.sleep(0.2)
c.ok("poke D40E 00")                       # NMIEN off: no VBI/DLI
# 2000: LDA #05 ; STA $0600 ; INX ; JMP $2000
c.ok("poke 2000 A9 05 8D 00 06 E8 4C 00 20"); c.ok("poke 600 00")
c.ok("setreg P 34"); c.ok("setreg X 00"); c.ok("setpc 2000")
c.ok("step 1"); time.sleep(0.3); r = regs()
chk("step1 PC", r['PC'], '2002'); chk("step1 A", r['A'], '05')
c.ok("step 1"); time.sleep(0.3); r = regs()
chk("step2 PC", r['PC'], '2005'); chk("step2 mem600", c.ok("peek 600"), b'05')
c.ok("step 2"); time.sleep(0.3); r = regs()
chk("step 2 (INX,JMP) PC", r['PC'], '2000'); chk("X after INX", r['X'], '01')
c.ok("bp 2005"); c.ok("run"); time.sleep(0.5); r = regs()
chk("bp hit PC", r['PC'], '2005')
x1 = r['X']; c.ok("run"); time.sleep(0.5); r = regs()      # resume past bp, loop, hit again
chk("resume re-hits bp at", r['PC'], '2005'); chk("X advanced across loop", r['X'] != x1, True)
c.ok("bp 2005 clear"); c.ok("bp clear")
c.ok("run 3"); time.sleep(0.5); chk("run 3 frames then paused (regs answer)", c.ok("regs").startswith(b"PC="), True)
pid = int(subprocess.check_output(["pgrep","-f","atari800 -turbo -nobasic -rpc"]).split()[0])
c.cmd("quit"); time.sleep(1)
alive = subprocess.run(["kill","-0",str(pid)],capture_output=True).returncode == 0
chk("process exited after quit", alive, False)
print("FAILURES:", fails); sys.exit(1 if fails else 0)
