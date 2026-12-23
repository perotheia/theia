// What a node library was built against, and how it says so.
//
// A node in a shared library shares inline code and object layouts with the process that loads
// it. One field more in GenServer and the library still loads, says ok, and never answers. So
// the build hashes every header of the runtime (THEIA_RUNTIME_HEADERS_ID, runtime_id.bzl), and
// the library carries the result in an ELF note, which can be read without loading it.
#pragma once

#include "theia_runtime_headers_id.hh"   // generated: #define THEIA_RUNTIME_HEADERS_ID "<hash>"

#include <cstddef>
#include <string>                         // _GLIBCXX_USE_CXX11_ABI

#define THEIA_STR2_(x) #x
#define THEIA_STR_(x) THEIA_STR2_(x)
#if defined(__clang__)
#define THEIA_COMPILER_ "clang" THEIA_STR_(__clang_major__)
#else
#define THEIA_COMPILER_ "gcc" THEIA_STR_(__GNUC__)
#endif
#if defined(_GLIBCXX_USE_CXX11_ABI)
#define THEIA_CXXLIB_ "-cxx11abi" THEIA_STR_(_GLIBCXX_USE_CXX11_ABI)
#else
#define THEIA_CXXLIB_ "-libc++"
#endif
#define THEIA_RUNTIME_ID THEIA_RUNTIME_HEADERS_ID "-" THEIA_COMPILER_ THEIA_CXXLIB_

// The consumer's own id (its Qt, its common library ...), set by the library's build.
#ifndef THEIA_CONSUMER_ID
#define THEIA_CONSUMER_ID ""
#endif

namespace theia {
namespace runtime {

constexpr unsigned kNodeLibraryNoteType = 1;

// One ELF note, owner "Theia": the two ids, each ended by a zero.
template <size_t N>
struct NodeLibraryNote {
    unsigned namesz = 6, descsz = N, type = kNodeLibraryNoteType;
    char     name[8] = "Theia";
    char     desc[(N + 3) & ~size_t{3}];
};

}  // namespace runtime
}  // namespace theia

// Once in every node library, at namespace scope. The literal holds a zero between the ids.
#define THEIA_NODE_LIBRARY_NOTE()                                                              \
    __attribute__((section(".note.theia"), used, aligned(4))) static const                      \
        ::theia::runtime::NodeLibraryNote<sizeof(THEIA_RUNTIME_ID "\0" THEIA_CONSUMER_ID)>      \
            theia_node_library_note{6, sizeof(THEIA_RUNTIME_ID "\0" THEIA_CONSUMER_ID),         \
                                    ::theia::runtime::kNodeLibraryNoteType, "Theia",            \
                                    THEIA_RUNTIME_ID "\0" THEIA_CONSUMER_ID}
