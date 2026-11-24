def can_build(env, platform):
    # miniupnpc requires `if_indextoname()`, which newlib does not provide on Horizon OS.
    return platform != "switch"


def configure(env):
    pass


def get_doc_classes():
    return [
        "UPNP",
        "UPNPDevice",
    ]


def get_doc_path():
    return "doc_classes"
