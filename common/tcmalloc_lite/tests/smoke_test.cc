#include "te/mem/tcmalloc_lite.h"

int main() {
    const char* version = te::mem::Version();
    return (version != nullptr && version[0] != '\0') ? 0 : 1;
}
