#pragma once
#include "windows.h"
struct UNICODE_STRING {
    USHORT Length, MaximumLength;
    wchar_t *Buffer;
};
using PUNICODE_STRING = UNICODE_STRING *;
struct OBJECT_ATTRIBUTES {
    ULONG Length;
    HANDLE RootDirectory;
    UNICODE_STRING *ObjectName;
    ULONG Attributes;
    void *SecurityDescriptor;
    void *SecurityQualityOfService;
};
using POBJECT_ATTRIBUTES = OBJECT_ATTRIBUTES *;
struct IO_STATUS_BLOCK {
    union {
        NTSTATUS Status;
        void *Pointer;
    };
    uintptr_t Information;
};
using PIO_STATUS_BLOCK = IO_STATUS_BLOCK *;
using FILE_INFORMATION_CLASS = int;
using PIO_APC_ROUTINE = void (*)(void *, IO_STATUS_BLOCK *, ULONG);
#define InitializeObjectAttributes(p, n, a, r, s)                                                            \
    (*(p) = OBJECT_ATTRIBUTES{sizeof(OBJECT_ATTRIBUTES), r, n, a, s, nullptr})
