HOOK_LOG = []

class PureBase:
    tag = "pure"

    def dead_base_method(self):
        import never_loaded_mod
        return never_loaded_mod.VALUE

    def live_base_method(self) -> str:
        return self.tag

class HookBase:
    def __init_subclass__(cls, **kwargs):
        super().__init_subclass__(**kwargs)
        HOOK_LOG.append(cls.__name__)
