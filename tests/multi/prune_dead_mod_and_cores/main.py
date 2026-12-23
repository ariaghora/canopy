"""Multi-module post-prune dead module & dead native-core elimination with sys.modules parity."""

import sys

import live_mod

svc = live_mod.Service()
print("compute:", live_mod.compute(20))
print("ping:", svc.ping())
print("live_in_sys:", "live_mod" in sys.modules)
print("dead_in_sys:", "dead_heavy" in sys.modules)
print("lzma_in_sys:", "lzma" in sys.modules)
