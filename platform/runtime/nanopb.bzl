"""Hermetic nanopb codec generation for the runtime.

The generator is nanopb's protoc plugin built from the pinned release
(//third_party/nanopb) and protoc comes from the protobuf module, so building the runtime needs no host-installed
nanopb_generator or libprotobuf-nanopb. A `<name>.options` file next to the
.proto is passed explicitly (nanopb_generator used to auto-load it).
"""

def nanopb_codec(name, proto, options = None, out_dir = None):
    """Generates <stem>.pb.c and <stem>.pb.h beside the proto.

    Args:
      name: genrule name.
      proto: the .proto, in this package.
      options: optional nanopb .options file, in this package.
      out_dir: package-relative directory of the outputs; defaults to the
        proto's directory, so `#include "<dir>/<stem>.pb.h"` keeps working.
    """
    directory, _, base = proto.rpartition("/")
    stem = base[:-len(".proto")]
    out_dir = directory if out_dir == None else out_dir
    prefix = out_dir + "/" if out_dir else ""
    outs = [prefix + stem + ".pb.c", prefix + stem + ".pb.h"]
    option_flag = ""
    srcs = [proto]
    if options:
        srcs.append(options)
        option_flag = " --nanopb_opt=-f$(execpath %s)" % options
    native.genrule(
        name = name,
        srcs = srcs,
        outs = outs,
        tools = ["@protobuf//:protoc", "@nanopb//:protoc-gen-nanopb"],
        cmd = ("NANOPB_PB2_NO_REBUILD=1 $(execpath @protobuf//:protoc)" +
               " --plugin=protoc-gen-nanopb=$(execpath @nanopb//:protoc-gen-nanopb)" +
               " -I$$(dirname $(execpath %s))" % proto +
               option_flag +
               " --nanopb_opt=--library-include-format=quote" +
               " --nanopb_out=$$(dirname $(execpath %s))" % outs[0] +
               " $(execpath %s)" % proto),
    )
