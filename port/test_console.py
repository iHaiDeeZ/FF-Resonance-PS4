"""Small synthetic launcher transcripts, independent of hardware logs."""
import unittest
from check_console import verify

class LaunchTests(unittest.TestCase):
    def test_video_and_exit(self):
        for version,slots,message,stage in (
            ("01.37",(0,1),"2 black buffers shown","startup clears"),
            ("01.38",(0,1,0),"3 startup frames shown","flip and assets"),
            ("01.44",(0,1,0,1,0,1),"6 startup frames shown","1080p startup"),
            ("01.43",(0,1,0),"3 startup frames shown","Npad setup"),
            ("01.42",(0,1,0),"3 startup frames shown","stereo mixer"),
            ("01.41",(0,1,0),"3 startup frames shown","loading thread"),
            ("01.40",(0,1,0),"3 startup frames shown","audio setup"),
            ("01.39",(0,1,0),"3 startup frames shown","account and saves"),
        ):
            local=["main 0x00000000","PASS: UE "+stage]
            launch=[version+" main entered 0x00000000",local[0],local[1]+" 0x00000000"]
            launch.extend(f"VideoOut presented slot 0x{i:08x}" for i in slots)
            launch.extend(["PASS: "+message+" 0x00000000","message dialog terminated 0x00000000",
                           "requesting shell exit 0x00000000"])
            self.assertEqual(verify(launch,local,version),len(slots)+3)
            for i in range(len(launch)):
                with self.assertRaises(ValueError):
                    verify(launch[:i]+launch[i+1:],local,version)
            with self.assertRaises(ValueError):
                verify(launch+launch[:1],local,version)

if __name__=="__main__":
    unittest.main()
