"""nanopb code for a .proto, made by the build's own tools: for the runtime, every message
package, and the packages of a workspace that uses Theia.

The generator is nanopb's protoc plugin from the pinned release (//third_party/nanopb), protoc
is the protobuf module's. Nothing is taken from the host, and both ends of the wire and the
library they link come from one release.
"""

_PROTOC = Label("@protobuf//:protoc")
_PLUGIN = Label("@nanopb//:protoc-gen-nanopb")

def nanopb_codec(name, proto, options = None, out_dir = None, path = None, imports = {}, **kwargs):
    """Generates <stem>.pb.c and <stem>.pb.h beside the proto.

    Args:
      name: genrule name.
      proto: the .proto, in this package.
      options: its nanopb .options file. It must lie beside the proto, with the same stem.
      out_dir: package-relative directory of the outputs; defaults to the
        proto's directory, so `#include "<dir>/<stem>.pb.h"` keeps working.
      path: the name others import the proto by, "system/services/ucm/ucm.proto". It becomes
        the generated #include. Defaults to the bare file name.
      imports: what the proto imports, and the .options of those: {label: import path}.
      **kwargs: for the genrule.
    """
    directory, _, base = proto.rpartition("/")
    stem = base[:-len(".proto")]
    out_dir = directory if out_dir == None else out_dir
    prefix = out_dir + "/" if out_dir else ""
    outs = [prefix + stem + ".pb.c", prefix + stem + ".pb.h"]
    path = path or base

    # A root is where a file lies, less the name it is imported by.
    cmd = ["set -e; roots=; opts=;"]
    for label, name_in_root in [(proto, path)] + list(imports.items()):
        cmd.append("f=./$(execpath %s); r=$${f%%/%s};" % (label, name_in_root))
        cmd.append("case \"$$roots \" in *\" -I$$r \"*) ;; *)" +
                   " roots=\"$$roots -I$$r\"; opts=\"$$opts --nanopb_opt=-I$$r\";; esac;")
    cmd.append("out=$(RULEDIR)/%s_nanopb; mkdir -p $$out;" % name)
    cmd.append("NANOPB_PB2_NO_REBUILD=1 $(execpath %s)" % _PROTOC +
               " --plugin=protoc-gen-nanopb=$(execpath %s)" % _PLUGIN +
               " $$roots $$opts --nanopb_opt=--library-include-format=quote" +
               " --nanopb_out=$$out %s;" % path)
    generated = path[:-len(".proto")]
    cmd.append("mv $$out/%s.pb.c $(execpath %s);" % (generated, outs[0]))
    cmd.append("mv $$out/%s.pb.h $(execpath %s)" % (generated, outs[1]))
    native.genrule(
        name = name,
        srcs = [proto] + ([options] if options else []) + list(imports.keys()),
        outs = outs,
        tools = [_PROTOC, _PLUGIN],
        cmd = " ".join(cmd),
        **kwargs
    )
