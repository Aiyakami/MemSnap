// obfstr.h — compile-time XOR string obfuscation.
//
// Each literal is XOR-encoded into a constexpr array at compile time, so the
// binary contains no contiguous plaintext for any of the strings routed
// through OB_STR(). At each use point the encoded array is decoded into a
// stack buffer that is zeroed on scope exit. The decode loads the encoded
// bytes through a volatile-qualified pointer so the optimizer cannot fold
// the decryption back into plaintext constants.
#pragma once

#include <cstring>

namespace obf {

template <unsigned N>
struct Enc {
    char data[N];

    static constexpr unsigned char key(unsigned i) {
        return static_cast<unsigned char>((N * 73u + i * 29u + 11u) & 0xffu);
    }

    constexpr Enc(const char (&s)[N]) : data{} {
        for (unsigned i = 0; i < N; ++i) {
            data[i] = static_cast<char>(static_cast<unsigned char>(s[i]) ^ key(i));
        }
    }
};

template <unsigned N>
struct Dec {
    char buf[N];

    explicit Dec(const Enc<N>& e) {
        // Read the encoded bytes through a volatile-qualified pointer: the
        // compiler must emit real loads and cannot substitute the encoded
        // array's initializer for the loaded values, so the XOR below stays
        // a genuine runtime operation and the plaintext never materializes
        // as a foldable constant in .rodata.
        const volatile char* src = e.data;
        for (unsigned i = 0; i < N; ++i) {
            buf[i] = static_cast<char>(static_cast<unsigned char>(src[i]) ^ Enc<N>::key(i));
        }
    }

    ~Dec() {
        volatile char* vp = buf;
        for (unsigned i = 0; i < N; ++i) vp[i] = 0;
    }

    const char* c_str() const { return buf; }
};

template <unsigned N>
Dec<N> decode(const Enc<N>& e) {
    return Dec<N>(e);
}

}  // namespace obf

// The lambda holds the encoded array as a function-local `static constexpr`
// so the plaintext literal never materializes at runtime.
#define OB_STR(s)                                        \
    (::obf::decode([]() -> const ::obf::Enc<sizeof(s)>& { \
        static constexpr ::obf::Enc<sizeof(s)> enc{s};    \
        return enc;                                       \
    }()).c_str())
