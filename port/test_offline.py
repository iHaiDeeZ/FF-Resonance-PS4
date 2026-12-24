"""Offline save object lifetime and repeat mount checks."""
import unittest
from service_trace import offline_service

class OfflineTests(unittest.TestCase):
    def test_remount(self):
        replies=[]
        state=dict(emu=self,exchange=lambda *a:replies.append(a),ok=0x4f434653,magic=0x49434653)
        mounts=set()
        def call(obj,cmd,kind=0x100001,path=None):
            m=[0]*64
            m[4:6]=[kind,obj]
            m[8:11]=[state["magic"],1,cmd]
            m[0]=6
            if path is not None:
                self.path=path
                m[0],m[2],m[3]=0x10006,0x3010000,0x8000
            return offline_service(state,mounts,None,0x115,tuple(m))
        for _ in range(2):
            self.assertTrue(call(1,51,0x580001))
            self.assertEqual(replies[-1][-1],3)
            self.assertTrue(call(3,7,path=b"/"))
            self.assertTrue(call(3,7,path=b"/DebugMenu"))
            self.assertEqual(replies[-1][-2],0x202)
            self.assertTrue(call(3,7,path=b"/OptionSaveData"))
            self.assertEqual(replies[-1][-2],0x202)
            self.assertFalse(call(3,7,path=b"/../OptionSaveData"))
            self.assertTrue(call(3,9,path=b"/"))
            self.assertEqual(mounts,{3,4})
            self.assertTrue(call(4,1))
            self.assertEqual(replies[-1][-2:],(0,0))
            self.assertTrue(call(4,0,2))
            self.assertFalse(call(4,1))
            self.assertTrue(call(3,0,2))
            self.assertFalse(mounts)

    def mem_read(self,addr,size):
        self.assertEqual((addr,size),(0x8000,769))
        return self.path.ljust(size,bytes(1))

if __name__=="__main__":
    unittest.main()
