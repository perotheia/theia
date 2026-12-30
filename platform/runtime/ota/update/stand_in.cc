// A program that stays until it is ended, for the boards of test_theia_update.py. The test lays it under
// many names. A copy of /bin/sleep does not do: where coreutils is one program for all commands (Ubuntu
// 26.04, busybox), it goes by the name it is called by, and ends at once under any other.
#include <unistd.h>

int main() {
    for (;;) ::pause();
}
