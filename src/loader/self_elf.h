#ifndef MLB17_SELF_ELF_H
#define MLB17_SELF_ELF_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PS4 ELF/SELF magic & segment/dynamic constants */
#define SELF_MAGIC_PS4        0x1D3D154Fu
#define PT_LOAD               1u
#define PT_DYNAMIC            2u
#define PT_TLS                7u
#define PT_SCE_DYNLIBDATA     0x61000000u
#define PT_SCE_PROC_PARAM     0x61000001u
#define PT_SCE_MODULE_PARAM   0x61000002u
#define PT_SCE_RELRO          0x61000010u
#define PT_GNU_EH_FRAME       0x6474E550u

#define DT_NULL               0x00000000ULL
#define DT_INIT               0x0000000CULL
#define DT_FINI               0x0000000DULL
#define DT_INIT_ARRAY         0x00000019ULL
#define DT_FINI_ARRAY         0x0000001AULL
#define DT_INIT_ARRAYSZ       0x0000001BULL
#define DT_FINI_ARRAYSZ       0x0000001CULL
#define DT_PREINIT_ARRAY      0x00000020ULL
#define DT_PREINIT_ARRAYSZ    0x00000021ULL
#define DT_SCE_NEEDED_MODULE  0x6100000FULL
#define DT_SCE_EXPORT_LIB     0x61000013ULL
#define DT_SCE_IMPORT_LIB     0x61000015ULL
#define DT_SCE_PLTGOT         0x61000027ULL
#define DT_SCE_JMPREL         0x61000029ULL
#define DT_SCE_PLTRELSZ       0x6100002DULL
#define DT_SCE_RELA           0x6100002FULL
#define DT_SCE_RELASZ         0x61000031ULL
#define DT_SCE_STRTAB         0x61000035ULL
#define DT_SCE_STRSZ          0x61000037ULL
#define DT_SCE_SYMTAB         0x61000039ULL
#define DT_SCE_SYMTABSZ       0x6100003FULL

#define R_X86_64_NONE         0u
#define R_X86_64_64           1u
#define R_X86_64_PC32         2u
#define R_X86_64_COPY         5u
#define R_X86_64_GLOB_DAT     6u
#define R_X86_64_JUMP_SLOT    7u
#define R_X86_64_RELATIVE     8u
#define R_X86_64_DTPMOD64     16u
#define R_X86_64_DTPOFF64     17u
#define R_X86_64_TPOFF64      18u

typedef enum LoaderError {
    LOADER_OK = 0,
    LOADER_ERR_INVALID_ARG = -1,
    LOADER_ERR_IO = -2,
    LOADER_ERR_BAD_MAGIC = -3,
    LOADER_ERR_TRUNCATED = -4,
    LOADER_ERR_ENCRYPTED_SEGMENT = -5,
    LOADER_ERR_COMPRESSED_UNSUPPORTED = -6,
    LOADER_ERR_OUT_OF_MEMORY = -7,
    LOADER_ERR_UNSUPPORTED_ARCH = -8
} LoaderError;

typedef struct SelfSegment {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
    const uint8_t *data; /* Points into owning buffer (raw) or NULL if BSS/absent */
} SelfSegment;

typedef struct SelfIdName {
    uint16_t id;
    char name[64];
} SelfIdName;

typedef struct SelfSymbolRef {
    char nid[16];
    char module[64];
    char library[64];
    uint8_t info;
    uint64_t value;
    bool is_import;
} SelfSymbolRef;

typedef struct SelfRawSym {
    char nid[16];
    char module[64];
    char library[64];
    uint8_t info;
    uint16_t shndx;
    uint64_t value;
    uint64_t size;
    bool has_nid;
} SelfRawSym;

typedef struct SelfReloc {
    uint64_t offset;
    uint32_t type;
    uint32_t sym_index;
    int64_t addend;
} SelfReloc;

typedef struct SelfImage {
    bool is_self;
    bool has_encrypted_segment;
    uint16_t elf_type;
    uint16_t elf_machine;
    uint64_t entry_point;
    uint32_t sdk_version;
    bool has_proc_param;
    bool has_module_param;
    uint64_t proc_param_vaddr;
    uint64_t module_param_vaddr;
    uint64_t eh_frame_hdr_vaddr;
    uint64_t eh_frame_hdr_size;

    bool has_init;
    uint64_t init_vaddr;
    bool has_fini;
    uint64_t fini_vaddr;
    uint64_t preinit_array_vaddr;
    uint64_t preinit_array_size;
    uint64_t init_array_vaddr;
    uint64_t init_array_size;
    uint64_t fini_array_vaddr;
    uint64_t fini_array_size;
    uint64_t pltgot_vaddr;

    SelfSegment *segments;
    size_t segment_count;

    SelfIdName *needed_modules;
    size_t needed_module_count;

    SelfIdName *import_libs;
    size_t import_lib_count;

    SelfIdName *export_libs;
    size_t export_lib_count;

    SelfSymbolRef *symbols;
    size_t symbol_count;

    SelfRawSym *raw_symbols;
    size_t raw_symbol_count;

    SelfReloc *rela_entries;
    size_t rela_count;

    SelfReloc *jmprel_entries;
    size_t jmprel_count;

    uint64_t tls_vaddr;
    uint64_t tls_filesz;
    uint64_t tls_memsz;
    uint64_t tls_align;

    uint8_t *backing_buffer; /* Internal owned copy if loaded from file */
    size_t backing_size;
} SelfImage;

LoaderError self_parse_memory(const uint8_t *data, size_t size, SelfImage *out);
LoaderError self_load_file(const char *path, SelfImage *out);
void self_image_destroy(SelfImage *img);
const char *loader_error_name(LoaderError err);

#ifdef __cplusplus
}
#endif

#endif /* MLB17_SELF_ELF_H */
