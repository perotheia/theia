// The files of the tree: one group per file in a folder that only root can write, beside the
// base tree of executor.json. What a file may declare is decided here, for the supervisor and
// for `theia-tree check` alike.
#pragma once

#include "spec.h"

#include <set>
#include <string>
#include <sys/types.h>
#include <vector>

namespace supervisor {

inline constexpr const char* kTreeDir = "/usr/lib/theia/tree.d";

struct TreeFolder {
    std::string     path;
    std::set<uid_t> owners{0};   // whose folder, files and programs are taken
    std::string     root;        // the paths in the files lie under it ("" on a board; an image being checked)
    bool            is_default{true};
};

// $THEIA_TREE_DIR, or kTreeDir. Only in a folder that is named may the owner be this user too.
TreeFolder tree_folder();

struct Fragment {
    std::string           file;      // "NAME.json"
    std::string           group;     // NAME
    std::string           version;   // for people; nothing is decided by it
    std::string           text;      // the file's content
    std::string           why;       // empty: taken; else why it is refused
    std::unique_ptr<Node> tree;      // the group, when it is taken
    bool taken() const { return why.empty(); }
};

// Every *.json of the folder in the order of the names. Each is judged alone, against the base
// tree and the ones taken before it. A folder that is not there: none.
std::vector<Fragment> read_fragments(const TreeFolder& folder, const Node& base);

}  // namespace supervisor
