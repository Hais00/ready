#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""The Python store service must never service Epic or Steam requests.
Native social contracts live in ReadyEpicSocialTests and ReadySteamTests.
"""
import sys
import unittest
from pathlib import Path
import uuid

sys.path.insert(0,str(Path(__file__).resolve().parents[1]/"StoreBridge"))
import bridge

class NativeStoreRouting(unittest.TestCase):
    def test_external_adapters(self):
        self.assertEqual(set(bridge.dispatch({"operation":"capabilities"})["stores"]), {"gog","amazon"})

    def test_native_stores_are_rejected_before_login_or_transport(self):
        for store in ("steam","epic"):
            for name in ("authenticate","refresh","friends","social_snapshot","chat_send",
                         "achievements","download_run","library","launch_info"):
                with self.subTest(store=store, name=name), self.assertRaises(bridge.BridgeError) as e:
                    bridge.dispatch({"operation":name,"profileID":str(uuid.uuid4()),"store":store})
                self.assertEqual(e.exception.code, "invalid_store")

if __name__ == "__main__":
    unittest.main()
