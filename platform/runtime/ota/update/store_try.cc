// For the tests: store-try MACHINE KEY VALUE writes a key as UCM would.
#include "store.h"

#include <cstdlib>

int main(int argc, char** argv) {
    return argc == 4 && theia::update::store_put({static_cast<uint32_t>(std::atoi(argv[1]))}, argv[2], argv[3]) ? 0 : 1;
}
