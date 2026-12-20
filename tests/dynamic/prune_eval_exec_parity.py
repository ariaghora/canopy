"""Differential test ensuring user-code eval/exec disables unsafe pruning."""


def hidden_by_direct_calls(n: int) -> int:
    return n * 3 + 1


class EvalTarget:
    def compute_secret(self, x: int) -> int:
        return x * x + 7


# Direct code never references hidden_by_direct_calls or EvalTarget.compute_secret
expr1 = "hidden_by_direct_calls(14)"
expr2 = "EvalTarget().compute_secret(6)"
print("eval_fn:", eval(expr1))
print("eval_cls:", eval(expr2))

ns: dict[str, object] = {"EvalTarget": EvalTarget}
exec("res = EvalTarget().compute_secret(9)", ns)
print("exec_res:", ns["res"])
