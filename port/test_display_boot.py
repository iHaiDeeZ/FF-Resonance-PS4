import unittest
from display_boot import BufferQueue,words,pack_parcel,TOKEN
from gpu_boot import GpuBoot,block_offset

def request(*args):
    return pack_parcel(words(256,len(TOKEN))+TOKEN.encode('utf-16-le')+bytes(4)+words(*args))

class SurfaceTests(unittest.TestCase):
    def test_queue(self):
        g=GpuBoot()
        g.objects={60:(3932160,0x10000),64:(3932160,0x500000)}
        q=BufferQueue()
        def call(method,*args):return q.transact(method,request(*args),g)[16:]
        self.assertEqual(call(10,0,1,0),words(1280,720,0,0,0))
        for slot,handle in enumerate(g.objects):
            buf=[1,364,0,0x47424652,1280,720,1280,1]+[0]*6+[handle]+[0]*79
            call(14,slot,*buf)
            self.assertEqual(call(3,1,1280,720,0,768)[:12],words(slot,1,36))
            self.assertEqual(call(1,slot),words(*buf,0))
            with self.assertRaises(NotImplementedError):call(1,1-slot)
            queue=[slot,84,0]+[0]*12+[1,1,11]+[0]*6
            g.fence=10
            with self.assertRaises(ValueError):call(7,*queue)
            g.fence=11
            call(7,*queue)
        self.assertEqual([f[0] for f in q.frames],[0,1])
        with self.assertRaises(ValueError):q.transact(3,bytes(116),g)

    def test_resize(self):
        g=GpuBoot()
        g.objects={1:(3932160,0x10000),2:(8847360,0x500000)}
        q=BufferQueue()
        def call(cmd,*a):return q.transact(cmd,request(*a),g)[16:]
        def attach(w,h,handle):
            call(14,0,1,364,0,0x47424652,w,h,w,1,*([0]*6),handle,*([0]*79))
        call(10,0,1,0)
        attach(1280,720,1)
        call(3,1,1280,720,0,768)
        with self.assertRaises(NotImplementedError):call(11,1)
        call(14,0,0)
        call(11,1)
        self.assertIsNone(q.acquired)
        call(10,0,1,0)
        with self.assertRaises(ValueError):attach(1920,1080,1)
        attach(1920,1080,2)
        self.assertEqual(call(3,1,1920,1080,0,768)[:12],words(0,1,36))

    def test_clear(self):
        g=GpuBoot()
        g.regs={(0,r):0 for r in range(0x360,0x364)}
        g.mappings=[(0x10000,3932160,0x20000,219)]
        data=bytearray([255])*3932160
        def write(a,b):
            a-=0x20000
            data[a:a+len(b)]=b
        methods=[0xe1e,0xe1f,0xe1f,0xe1f,0xe1f,0x3fd,0x3fe,0x674]
        params=[0,65536,1280,720,0xd5000040,1280<<16,720<<16,60]
        setup=list(zip([0]*8,methods,params))
        g.clear_color(setup,write)
        self.assertEqual(data.count(0),1280*720*4)
        self.assertEqual(data[block_offset(5119,719,5120,16,1)],0)
        self.assertEqual(data[block_offset(0,720,5120,16,1)],255)
        g.regs[0,0x360]=g.regs[0,0x363]=0x3f800000
        g.clear_color(setup,write)
        for x,y in [(0,0),(63,17),(128,639),(5116,719)]:
            self.assertEqual(data[block_offset(x,y,5120,16,1)],255 if x%4 in (0,3) else 0)
        self.assertEqual(data[block_offset(1,720,5120,16,1)],255)
        data=bytearray([77])*8847360
        g.mappings=[(0x10000,len(data),0x20000,219)]
        params=[0,65536,1920,1080,0xd5000040,1920<<16,1080<<16,60]
        setup=list(zip([0]*8,methods,params))
        g.clear_color(setup,write)
        self.assertEqual(data.count(77),1920*(1152-1080)*4)
        self.assertEqual(data[block_offset(7679,1079,7680,16,1)],255)
        self.assertEqual(data[block_offset(0,1080,7680,16,1)],77)
        g.regs[0,0x360]=1
        with self.assertRaises(NotImplementedError):g.clear_color(setup,write)

if __name__=='__main__':
    unittest.main()
