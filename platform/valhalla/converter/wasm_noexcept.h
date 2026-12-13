// Force-included when building arm-recomp-core's codegen for the converter (wasm32-wasip1 has no C++
// exceptions here): a `throw` there is an internal consistency failure and becomes a loud abort.
#pragma once
#include <cstdio>
#include <cstdlib>
struct GbaConverterAbort {
    template <class T> void operator=(const T& e) const {
        std::fprintf(stderr, "converter: fatal: %s\n", e.what()); std::abort();
    }
};
#define throw GbaConverterAbort{} =
