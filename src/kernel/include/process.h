//==========================================
/// @file       process.h
/// @brief      
//==========================================

#pragma once

#ifndef PROCESS_H
#define PROCESS_H

#define ELF_IDENTITY_SIZE               16

#define ELF_IDENTITY_MAGIC_0            0
#define ELF_IDENTITY_MAGIC_1            1
#define ELF_IDENTITY_MAGIC_2            2
#define ELF_IDENTITY_MAGIC_3            3
#define ELF_IDENTITY_CLASS              4
#define ELF_IDENTITY_DATA_ENCODING      5
#define ELF_IDENTITY_VERSION            6
#define ELF_IDENTITY_OS_ABI             7
#define ELF_IDENTITY_ABI_VERSION        8
#define ELF_IDENTITY_PADDING_START      9

#define ELF_MAGIC_0                     0x7f
#define ELF_MAGIC_1                     'E'
#define ELF_MAGIC_2                     'L'
#define ELF_MAGIC_3                     'F'

#define ELF_CLASS_32                    1
#define ELF_CLASS_64                    2

#define ELF_DATA_ENCODING_LSB           1
#define ELF_DATA_ENCODING_MSB           2

#define ELF_VERSION_1                   1

#define ELF_TYPE_NONE                   0
#define ELF_TYPE_RELOCATABLE            1
#define ELF_TYPE_EXECUTABLE             2
#define ELF_TYPE_DYNAMIC                3

#define ELF_SECTION_TYPE_NULL           0
#define ELF_SECTION_TYPE_PROGRAM        1
#define ELF_SECTION_TYPE_SYMBOL_TABLE   2
#define ELF_SECTION_TYPE_STRING_TABLE   3
#define ELF_SECTION_TYPE_RELA           4
#define ELF_SECTION_TYPE_HASH           5
#define ELF_SECTION_TYPE_DYNAMIC        6
#define ELF_SECTION_TYPE_NOTE           7
#define ELF_SECTION_TYPE_NOBITS         8
#define ELF_SECTION_TYPE_REL            9
#define ELF_SECTION_TYPE_DYNSYM         11

#define ELF_SECTION_FLAG_WRITE          0x1
#define ELF_SECTION_FLAG_ALLOC          0x2
#define ELF_SECTION_FLAG_EXEC           0x4

#define ELF_MACHINE_X86_64              62

#define ELF_PROGRAM_TYPE_NULL           0
#define ELF_PROGRAM_TYPE_LOAD           1
#define ELF_PROGRAM_TYPE_DYNAMIC        2
#define ELF_PROGRAM_TYPE_INTERP         3
#define ELF_PROGRAM_TYPE_NOTE           4
#define ELF_PROGRAM_TYPE_PHDR           6
#define ELF_PROGRAM_TYPE_TLS            7

#define ELF_PROGRAM_FLAG_EXECUTE        0x1
#define ELF_PROGRAM_FLAG_WRITE          0x2
#define ELF_PROGRAM_FLAG_READ           0x4

#define ELF_RELOCATION_TYPE_NONE        0
#define ELF_RELOCATION_TYPE_64          1
#define ELF_RELOCATION_TYPE_PC32        2
#define ELF_RELOCATION_TYPE_GLOB_DAT    6
#define ELF_RELOCATION_TYPE_JUMP_SLOT   7
#define ELF_RELOCATION_TYPE_RELATIVE    8

#define ELF_SYMBOL_BIND(i)              ((i) >> 4)
#define ELF_SYMBOL_TYPE(i)              ((i) & 0xf)

#define ELF_RELOCATE_SYMBOL(s)          ((s) >> 32)
#define ELF_RELOCATE_TYPE(t)            ((t) & (u32)-1)

#define ELF_DYNAMIC_TAG_NULL            0
#define ELF_DYNAMIC_TAG_RELA            7
#define ELF_DYNAMIC_TAG_RELASZ          8
#define ELF_DYNAMIC_TAG_RELAENT         9

#include "libtype.h"
#include "memory/generic.h"
#include "sync/spinlock.h"
#include "libmap.h"

typedef struct __elf_header {
    u8 identity[ELF_IDENTITY_SIZE];
    u16 type;
    u16 machine;
    u32 version;
    u64 entry_point;
    u64 program_header_offset;
    u64 section_header_offset;
    u32 flags;
    u16 header_size;
    u16 program_header_entry_size;
    u16 program_header_count;
    u16 section_header_entry_size;
    u16 section_header_count;
    u16 string_table_index;
} elf_header_t;

typedef struct __elf_section_header {
    u32 name_offset;
    u32 type;
    u64 flags;
    u64 virtual_address;
    u64 file_offset;
    u64 size;
    u32 link;
    u32 info;
    u64 alignment;
    u64 entry_size;
} elf_section_header_t;

typedef struct __elf_symbol {
    u32 name_offset;
    u8 info;
    u8 other;
    u16 section_index;
    u64 value;
    u64 size;
} elf_symbol_t;

typedef struct __elf_program_header {
    u32 type;
    u32 flags;
    u64 file_offset;
    u64 virtual_address;
    u64 physical_address;
    u64 file_size;
    u64 memory_size;
    u64 alignment;
} elf_program_header_t;

typedef struct __elf_relocation_entry_t {
    u64 offset;
    u64 info;
    i64 addend;
} elf_relocation_entry_t;

typedef struct __elf_dynamic {
    i64 tag;
    u64 value;
} elf_dynamic_t;

typedef struct __process {
    u64 id;
    void* page_table;
    virtual_heap_t user_heap;
    spinlock_t lock;
    hashmap_t file_handles;

    struct __vthread* main_thread;
} process_t;

bool process_spawn(const char* path, process_t* process);
bool process_cleanup(process_t* process);

#endif // PROCESS_H