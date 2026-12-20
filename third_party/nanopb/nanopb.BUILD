# nanopb 0.4.9.1, built hermetically for the runtime codec (see
# //platform/runtime:nanopb.bzl). The BCR nanopb module's BUILD no longer loads
# under Bazel 9 (it calls the removed native cc_library), so the same release
# tarball is fetched directly and built here. protoc and the Python protobuf
# runtime both come from the protobuf module, so the generated nanopb_pb2.py
# matches the runtime it imports.
load("@rules_cc//cc:defs.bzl", "cc_library")
load("@rules_python//python:defs.bzl", "py_binary")

package(default_visibility = ["//visibility:public"])

licenses(["notice"])

exports_files(["LICENSE.txt"])

cc_library(
    name = "nanopb",
    srcs = ["pb_common.c", "pb_decode.c", "pb_encode.c"],
    hdrs = ["pb.h", "pb_common.h", "pb_decode.h", "pb_encode.h"],
    includes = ["."],
)

genrule(
    name = "nanopb_pb2",
    srcs = [
        "generator/proto/nanopb.proto",
        "generator/proto/google/protobuf/descriptor.proto",
    ],
    outs = ["generator/proto/nanopb_pb2.py"],
    tools = ["@protobuf//:protoc"],
    cmd = "$(execpath @protobuf//:protoc)" +
          " -I$$(dirname $(execpath generator/proto/nanopb.proto))" +
          " --python_out=$(@D) $(execpath generator/proto/nanopb.proto)",
)

genrule(
    name = "plugin_entry",
    srcs = ["generator/protoc-gen-nanopb"],
    outs = ["generator/protoc-gen-nanopb.py"],
    cmd = "cp $< $@",
)

py_binary(
    name = "protoc-gen-nanopb",
    srcs = glob(["generator/**/*.py"]) + [":nanopb_pb2", ":plugin_entry"],
    main = "generator/protoc-gen-nanopb.py",
    imports = ["generator", "generator/proto"],
    deps = ["@protobuf//:protobuf_python"],
)
