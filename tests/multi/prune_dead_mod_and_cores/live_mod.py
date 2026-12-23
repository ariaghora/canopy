def get_base():
    return object


def compute(x: int) -> int:
    return x * 2 + 1


class Service(get_base()):
    def ping(self) -> str:
        return "pong"

    def dead_heavy_call(self, text: str):
        import dead_heavy
        return dead_heavy.compress_and_norm(text)

    def dead_eval_call(self, src: str):
        import dead_heavy
        return dead_heavy.run_eval(src)
