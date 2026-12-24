"""Exercise command descriptors independently of the game trace."""
import struct
import unittest
from input_trace import InputSetup

class InputTests(unittest.TestCase):
    def setUp(self):
        self.pad=InputSetup()
        self.sent=[]
        self.copies=[]
        self.s=dict(emu=self,ok=0x4f434653,magic=0x49434653)

    def request(self,h,m):
        return self.pad.request(self.s,h,tuple(m+[0]*(64-len(m))),
                                lambda *r:self.sent.append(r),lambda a,b:self.copies.append((a,b)))

    def mem_read(self,a,n):
        self.assertEqual(a,0x70066548e8)
        return struct.pack("<9I",*range(8),32)[:n]

    def test_ids(self):
        for size in (36,4):
            self.assertTrue(self.request(0x190,[0x10006,0x8000000a,1,0,0,size<<16|0x1c0,
                                                0x66548e8,0,self.s["magic"],1,102,0,1]))
            self.assertEqual(len(self.copies[-1][1]),size)
            self.assertEqual(self.pad.ids,(*range(8),32) if size==36 else (0,))

    def test_vibration(self):
        for index in (0,1):
            cmd=[6,9,0,0,self.s["magic"],1,0,0,3|(index<<16)]
            self.assertTrue(self.request(0x1bb,cmd))
            cmd[6]=200
            self.assertTrue(self.request(0x190,cmd))
            self.assertEqual(self.sent[-1][-2:],(1,index+1))

    def test_unsupported(self):
        self.assertFalse(self.request(0x190,[6,8,0,0,self.s["magic"],1,999]))
        self.assertFalse(self.sent)

if __name__=="__main__":
    unittest.main()
