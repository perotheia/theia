"""Module extension wrapping the AGL SDK repository rule (bzlmod)."""
load(":sdk.bzl", "agl_sdk")

def _impl(_module_ctx):
    agl_sdk(name = "agl_sdk")

agl_sdk_ext = module_extension(implementation = _impl)
