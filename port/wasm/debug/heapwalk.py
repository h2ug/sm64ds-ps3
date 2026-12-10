import gdb, struct, collections
class Walk(gdb.Command):
    def __init__(self):
        super().__init__("heapwalk", gdb.COMMAND_USER)
    def invoke(self, arg, tty):
        base = int(gdb.parse_and_eval("(unsigned long)g_inst.w2c_memory.data"))
        inf = gdb.selected_inferior()
        def rd(a, n): return bytes(inf.read_memory(base + a, n))
        head = 0x89b0078
        used_head = struct.unpack("<I", rd(head + 0x24 - 0x0c + 0x0c, 4))[0]
        # ExpHeap head after the 0x24-byte NNS common head: freeList{head,tail}, usedList{head,tail}
        fl_head, fl_tail, ul_head, ul_tail = struct.unpack("<4I", rd(head + 0x24, 16))
        print("free list %08x..%08x used list %08x..%08x" % (fl_head, fl_tail, ul_head, ul_tail))
        sizes = collections.Counter(); total = 0; n = 0; a = ul_head; big = []
        while a and n < 200000:
            sig, attr, size, prev, nxt = struct.unpack("<HHIII", rd(a, 16))
            total += size + 16; n += 1
            sizes[size] += 1
            big.append((size, a, attr))
            a = nxt
        print("used blocks %d, bytes %d (%.1f MB)" % (n, total, total / 1048576))
        big.sort(reverse=True)
        for size, a, attr in big[:12]:
            print("  block %08x size %8d (0x%x) attr %04x" % (a, size, size, attr))
        print("most common sizes:", sizes.most_common(10))
Walk()
