#include "te/mem/tcmalloc_lite.h"

int main() {
    return te::mem::Version() == nullptr;
}
