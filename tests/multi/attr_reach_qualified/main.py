# Regression test for module-qualified attribute reachability:
# An unrelated `.main` or `.test` attribute access (like `pytest.main` / `args.test`)
# must NOT mark dead functions named `main` or `test` in `random` or other modules reachable,
# while direct `mod.fn`, chained `pkg.sub.fn`, re-exported alias `inner.fn`, and escaped module
# values (`call_esc(escaped_mod)`) MUST remain reachable.
import random
import lib_dead
import pkg.sub
from reexp import inner
import escaped_mod


class Runner:
    def test(self) -> str:
        return "runner.test"

    def main(self) -> str:
        return "runner.main"


def call_esc(m) -> int:
    return m.via_escape()


r = Runner()
print("runner:", r.test(), r.main())
rng = random.Random(42)
print("random:", rng.randint(1, 1000))
print("direct:", lib_dead.live())
print("chain:", pkg.sub.use_helper())
print("reexp:", inner.from_reexp())
print("escaped:", call_esc(escaped_mod))
