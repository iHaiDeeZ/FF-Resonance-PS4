"""Exercise the offline GPU request decoder without the game images."""
from gpu_boot import GpuBoot, decode
import struct
import unittest


class StartupTests(unittest.TestCase):
    def test_split_packet(self):
        pending=[]
        self.assertEqual(list(decode(struct.pack("<I",0x6003206d),pending)),[])
        self.assertEqual(list(decode(bytes(12),pending)),[(1,0x6d,0)]*3)
        self.assertFalse(pending)
        with self.assertRaises(ValueError):list(decode(struct.pack("<I",0x6003206d)))

    def test_linear_dma(self):
        g=GpuBoot()
        data=bytearray(range(64))
        g.mappings=[(0x10000,64,0,0)]
        g.regs={(4,0x100):0,(4,0x101):0x10000,(4,0x102):0,(4,0x103):0x10008,
                (4,0x106):16,(4,0xc0):0x186}
        def read(a,n):return data[a:a+n]
        def write(a,b):data[a:a+len(b)]=b
        g.copy_linear_to_block(read,write)
        self.assertEqual(data[8:24],bytes(range(16)))
        g.regs.update({(4,0xc0):0x586,(4,0x1c0):0x01020304,(4,0x1c2):0x34444,(4,0x106):3})
        g.copy_linear_to_block(read,write)
        self.assertEqual(data[8:20],bytes.fromhex("04030201")*3)
        self.assertEqual(data[20:24],bytes(range(12,16)))
        g.regs[4,0x1c2]=0
        with self.assertRaises(NotImplementedError):g.copy_linear_to_block(read,write)

    def test_packet_modes(self):
        seq=[0x20020010,9,10, 0x60020011,11,12, 0xa0030012,13,14,15, 0x80030014]
        self.assertEqual(list(decode(struct.pack("<11I",*seq))),
                         [(0,16,9),(0,17,10),(0,17,11),(0,17,12),(0,18,13),
                          (0,19,14),(0,19,15),(0,20,3)])

    def test_malformed_commands(self):
        for word in [0x20020000,0xc0000000]:
            with self.assertRaises(ValueError):
                list(decode(struct.pack("<I",word)))

    def test_copy_partial_tile(self):
        gpu=GpuBoot()
        gpu.mappings=[(4096,64,100,0),(8192,512,200,0)]
        gpu.regs={(4,k):v for k,v in {
            0xc0:0x286,0x100:0,0x101:4096,0x102:0,0x103:8192,
            0x104:32,0x106:19,0x107:2,0x1c3:0,0x1c4:64,
            0x1c5:8,0x1c7:0,0x1c8:0}.items()}
        mem=bytearray(712)
        mem[100:164]=bytes(range(64))
        def write(a,data):
            mem[a:a+len(data)]=data
        gpu.copy_linear_to_block(lambda a,n:mem[a:a+n],write)
        self.assertEqual(mem[200:235],bytes([*range(16),*range(32,48),16,17,18]))
        self.assertEqual(mem[235:251],bytes(13)+bytes([48,49,50]))
        self.assertEqual(gpu.copy_bytes,38)

    def test_release_order(self):
        gpu=GpuBoot()
        gpu.devices=list(range(4))
        gpu.objects={4:(512,0x10000)}
        gpu.mappings=[(8192,512,0x10000,0)]
        def ioctl(fd,cmd,arg):
            size=len(arg)<<16
            m=[0]*23
            m[:4]=[0x1110006,0xc0b,size,0x100]
            m[12:18]=[0x49434653,1,1,0,fd,cmd]
            m[21:23]=[0x100,size]
            return gpu.dispatch(tuple(m),lambda a,n:arg,0)[1][0][2]
        free=struct.pack("<I20x",4)
        with self.assertRaises(ValueError): ioctl(5,0xc0180105,free)
        ioctl(4,0xc0084105,struct.pack("<Q",8192))
        with self.assertRaises(ValueError): gpu.translate(8192,1)
        with self.assertRaises(ValueError): ioctl(4,0xc0084105,struct.pack("<Q",8192))
        self.assertEqual(ioctl(5,0xc0180105,free),struct.pack("<IIQII",4,0,0,512,0))
        self.assertEqual(ioctl(5,0xc0080101,struct.pack("<II",128,0)),struct.pack("<II",128,8))

    def test_mapping_boundaries(self):
        gpu=GpuBoot()
        gpu.next_va={4096:(0x1000,0x5000)}
        self.assertEqual(gpu.alloc(4096,0x1234,8192),8192)
        self.assertEqual(gpu.alloc(4096,4096,4096),0x4000)
        with self.assertRaises(AssertionError):
            gpu.alloc(4096,1,4096)
        gpu.mappings=[(8192,0x1234,0x1500000000,0)]
        self.assertEqual(gpu.translate(8192+0x1230,4),0x1500001230)
        for va,n in [(8191,1),(8192,0),(8192+0x1230,5)]:
            with self.assertRaises(ValueError):
                gpu.translate(va,n)


if __name__=="__main__":
    unittest.main()
