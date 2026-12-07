"""SFS\\0: block sizes, limits, structure growth, recovery."""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from sfs.shared import SFSTests


class TestSFS0(SFSTests, unittest.TestCase):
    DOS_TYPE = 0x53465300
    VERSION = 3


if __name__ == "__main__":
    unittest.main()
