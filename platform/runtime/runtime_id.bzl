"""The id of the runtime a node library is built against."""

def runtime_headers_id(name, hdrs, out):
    """theia_runtime_headers_id.hh: a hash over `hdrs`, by file name and content.

    Strict on purpose: a changed comment changes the id. Rebuilding a library costs less than
    finding out why a node with one field more never answers.
    """
    native.genrule(
        name = name,
        srcs = hdrs,
        outs = [out],
        cmd = """
            id=$$(for f in $(SRCS); do echo "$$(basename $$f) $$(sha256sum < $$f)"; done | LC_ALL=C sort | sha256sum | cut -c1-16)
            printf '#pragma once\\n#define THEIA_RUNTIME_HEADERS_ID "%s"\\n' $$id > $@
        """,
    )
