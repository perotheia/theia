"""pkg_stage.bzl — the staging step shared by pkg_deb (.deb) and pkg_rpm (.rpm).

Both rules lay their payload out the same way before packing, so a .deb and an
.rpm of one target hold the same files at the same paths with the same modes:

  * `files` — single file → absolute dest (binaries, scripts, configs);
  * `data` + `prefix` (+ `strip_prefix`) — whole trees staged under `prefix`,
    keeping each file's workspace-relative short_path.

Files under any bin/ or sbin/ dir are executables (0755); everything else is
data (0644). /opt/theia/bin/<name> is the FC binary layout.
"""

def exec_mode(dest):
    return "755" if ("/bin/" in dest or "/sbin/" in dest) else "644"

def stage_inputs(ctx):
    """(src_files, copy_cmds): the inputs, and the shell lines that install
    them under "$STAGE". The lines read each source from a "$SRC<i>" variable
    (see src_vars)."""
    src_files = []
    copy_cmds = []
    for src_label, dest_path in ctx.attr.files.items():
        fl = src_label.files.to_list()
        if len(fl) != 1:
            fail("files entry must resolve to exactly 1 file, got %d for %s" %
                 (len(fl), dest_path))
        idx = len(src_files)
        src_files.append(fl[0])
        copy_cmds.append(
            "install -D -m " + exec_mode(dest_path) +
            " \"$SRC" + str(idx) + "\" \"$STAGE" + dest_path + "\"",
        )
    for f in ctx.files.data:
        rel = f.short_path
        if ctx.attr.strip_prefix and rel.startswith(ctx.attr.strip_prefix):
            rel = rel[len(ctx.attr.strip_prefix):].lstrip("/")
        dest = ctx.attr.prefix.rstrip("/") + "/" + rel
        idx = len(src_files)
        src_files.append(f)
        copy_cmds.append(
            "install -D -m " + exec_mode(dest) +
            " \"$SRC" + str(idx) + "\" \"$STAGE" + dest + "\"",
        )
    return src_files, copy_cmds

def src_vars(src_files):
    return ["SRC" + str(i) + "='" + f.path + "'" for i, f in enumerate(src_files)]
