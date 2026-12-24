import unittest
from physical import release

class ReleaseTests(unittest.TestCase):
    def test_split_and_release(self):
        m={0x1000:0x11000}
        release(m,0x1000,0x1000)
        self.assertEqual(m,{0x2000:0x10000})
        release(m,0x2000,0x10000)
        self.assertFalse(m)
        m={0x4000:0x4000}
        release(m,0x5000,0x2000)
        self.assertEqual(m,{0x4000:0x1000,0x7000:0x1000})

    def test_cross_mapping(self):
        m={0x4000:0x2000,0x1000:0x3000}
        release(m,0x2000,0x3000)
        self.assertEqual(m,{0x1000:0x1000,0x5000:0x1000})

    def test_invalid_is_atomic(self):
        m={0x1000:0x1000,0x3000:0x1000}
        before=m.copy()
        for a,n in ((0x1000,0x3000),(0x1001,4096),(0x1000,0),(0x4000,4096)):
            with self.assertRaises(ValueError):release(m,a,n)
            self.assertEqual(m,before)

if __name__=="__main__":
    unittest.main()
