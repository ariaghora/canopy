def __getattr__(name: str):
    if name == "dynamic_val":
        import star_helper
        return star_helper.helper_val() + 10
    raise AttributeError(name)
