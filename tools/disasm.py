import sys, struct
from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
img = open(sys.argv[1], 'rb').read()
cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
for a in sys.argv[3:]:
    a = int(a, 16); n = int(sys.argv[2])
    print(f"---- BR @ {a:x}")
    for i in cs.disasm(img[a-4*n:a+4], a-4*n):
        print(f"  {i.address:8x}: {i.mnemonic} {i.op_str}")
