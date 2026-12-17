/*
 * msvcp140.dll -- The C++ library of Visual Studio 2015 and later, as far
 * as a program has reached into it: std::_Xlength_error and
 * std::_Xout_of_range, which a std::vector or std::wstring calls when it
 * overflows. They throw std::length_error and std::out_of_range, laid out
 * as Visual C++'s headers lay them out, so a program's catch by type and
 * its calls to what() and the copy and destructor find what they expect.
 */

extern "C" {
/* std::exception's data (vcruntime_exception.h). */
struct __std_exception_data {
    const char *_What;
    bool _DoFree;
};
__declspec(dllimport) void __cdecl __std_exception_copy(const __std_exception_data *from, __std_exception_data *to);
__declspec(dllimport) void __cdecl __std_exception_destroy(__std_exception_data *data);
__declspec(dllimport) void __cdecl free(void *block);
}

/* type_info's vftable: the type descriptors of what this DLL throws point at
 * it, and nothing reads it. */
__asm__(".section .rdata,\"dr\"\n"
        "\"??_7type_info@@6B@\":\n\t"
        ".long 0\n"
        ".text");

/* The deleting destructors' operator delete. */
void __cdecl operator delete(void *block) noexcept {
    free(block);
}

void __cdecl operator delete(void *block, unsigned int) noexcept {
    free(block);
}

namespace std {

class exception {
public:
    exception() noexcept : _Data() {}
    explicit exception(const char *message) noexcept : _Data() {
        __std_exception_data init = {message, true};
        __std_exception_copy(&init, &_Data);
    }
    exception(const exception &other) noexcept : _Data() {
        __std_exception_copy(&other._Data, &_Data);
    }
    exception &operator=(const exception &other) noexcept {
        if (this != &other) {
            __std_exception_destroy(&_Data);
            __std_exception_copy(&other._Data, &_Data);
        }
        return *this;
    }
    virtual ~exception() noexcept {
        __std_exception_destroy(&_Data);
    }
    virtual const char *what() const {
        return _Data._What != nullptr ? _Data._What : "Unknown exception";
    }

private:
    __std_exception_data _Data;
};

class logic_error : public exception {
public:
    explicit logic_error(const char *message) : exception(message) {}
};

class length_error : public logic_error {
public:
    explicit length_error(const char *message) : logic_error(message) {}
};

class out_of_range : public logic_error {
public:
    explicit out_of_range(const char *message) : logic_error(message) {}
};

[[noreturn]] void __cdecl _Xlength_error(const char *message) {
    throw length_error(message);
}

[[noreturn]] void __cdecl _Xout_of_range(const char *message) {
    throw out_of_range(message);
}

}  // namespace std
