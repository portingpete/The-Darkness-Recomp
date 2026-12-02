#pragma once
#include "windows.h"
struct PSAPI_WORKING_SET_EX_INFORMATION {
    void *VirtualAddress;
    struct {
        uintptr_t Valid : 1;
        uintptr_t ShareCount : 3;
        uintptr_t Win32Protection : 11;
        uintptr_t Shared : 1;
        uintptr_t Node : 6;
        uintptr_t Locked : 1;
        uintptr_t LargePage : 1;
        uintptr_t Reserved : 7;
        uintptr_t Bad : 1;
    } VirtualAttributes;
};
BOOL K32QueryWorkingSetEx(HANDLE, void *, DWORD);
