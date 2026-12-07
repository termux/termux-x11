#include <stdint.h>
#include <stdlib.h>
#include "utils.h"

char *utf16ToUtf8(const char16_t *text, size_t length) {
    auto *out = (char*) malloc(length * 3 + 1), *p = out;
    for (size_t i = 0; out && i < length; i++) {
        uint32_t c = text[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < length && text[i + 1] >= 0xdc00 && text[i + 1] < 0xe000)
            c = 0x10000 + ((c - 0xd800) << 10) + (text[++i] - 0xdc00);
        if (c < 0x80)
            *p++ = (char) c;
        else if (c < 0x800)
            *p++ = (char) (0xc0 | c >> 6), *p++ = (char) (0x80 | (c & 0x3f));
        else if (c < 0x10000)
            *p++ = (char) (0xe0 | c >> 12), *p++ = (char) (0x80 | (c >> 6 & 0x3f)), *p++ = (char) (0x80 | (c & 0x3f));
        else
            *p++ = (char) (0xf0 | c >> 18), *p++ = (char) (0x80 | (c >> 12 & 0x3f)), *p++ = (char) (0x80 | (c >> 6 & 0x3f)), *p++ = (char) (0x80 | (c & 0x3f));
    }
    if (out)
        *p = 0;
    return out;
}

ssize_t utf8ToUtf16(const char *text, char16_t *out, size_t size) {
    size_t length = 0;
    for (auto *p = (const uint8_t*) text; *p;) {
        uint32_t c = *p++;
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        bool stray = (c >= 0x80 && !extra) || c >= 0xf8;
        c &= extra ? 0x3f >> extra : 0x7f;
        for (; extra && (*p & 0xc0) == 0x80; extra--)
            c = c << 6 | (*p++ & 0x3f);
        if (stray || extra || c > 0x10ffff)
            c = 0xfffd;
        if (length + (c >= 0x10000 ? 2 : 1) > size)
            return -1;
        if (c >= 0x10000) {
            out[length++] = (char16_t) (0xd800 + ((c - 0x10000) >> 10));
            out[length++] = (char16_t) (0xdc00 + (c & 0x3ff));
        } else
            out[length++] = (char16_t) c;
    }
    return (ssize_t) length;
}

const ElfW(Dyn) *dynamicSection(const dl_phdr_info *info) {
    for (int i = 0; i < info->dlpi_phnum; i++)
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC)
            return (const ElfW(Dyn)*) (info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    return nullptr;
}

/* Wine's find_symbol (loader/preloader.c) */
void *findSymbol(const dl_phdr_info *info, const char *var, int type) {
    auto elfHash = [](const char *name) {
        unsigned int hi, hash = 0;
        while (*name) {
            hash = (hash << 4) + (unsigned char) *name++;
            hi = hash & 0xf0000000;
            hash ^= hi;
            hash ^= hi >> 24;
        }
        return hash;
    };
    auto gnuHash = [](const char *name) {
        unsigned int h = 5381;
        while (*name)
            h = h * 33 + (unsigned char) *name++;
        return h;
    };
    const ElfW(Dyn) *dyn = dynamicSection(info);
    const ElfW(Sym) *symtab = nullptr;
    const Elf32_Word *hashtab = nullptr;
    const Elf32_Word *gnuHashtab = nullptr;
    const char *strings = nullptr;
    Elf32_Word idx;

    if (!dyn)
        return nullptr;

    while (dyn->d_tag) {
        if (dyn->d_tag == DT_STRTAB)
            strings = (const char*) (dyn->d_un.d_ptr + info->dlpi_addr);
        if (dyn->d_tag == DT_SYMTAB)
            symtab = (const ElfW(Sym)*) (dyn->d_un.d_ptr + info->dlpi_addr);
        if (dyn->d_tag == DT_HASH)
            hashtab = (const Elf32_Word*) (dyn->d_un.d_ptr + info->dlpi_addr);
        if (dyn->d_tag == DT_GNU_HASH)
            gnuHashtab = (const Elf32_Word*) (dyn->d_un.d_ptr + info->dlpi_addr);
        dyn++;
    }

    if (!symtab || !strings)
        return nullptr;

    if (gnuHashtab) {
        const unsigned int hash = gnuHash(var);
        const Elf32_Word nbuckets = gnuHashtab[0];
        const Elf32_Word symbias = gnuHashtab[1];
        const Elf32_Word nwords = gnuHashtab[2];
        const ElfW(Addr) *bitmask = (const ElfW(Addr)*) (gnuHashtab + 4);
        const Elf32_Word *buckets = (const Elf32_Word*) (bitmask + nwords);
        const Elf32_Word *chains = buckets + nbuckets - symbias;

        if (!(idx = buckets[hash % nbuckets]))
            return nullptr;
        do {
            if ((chains[idx] & ~1u) == (hash & ~1u) &&
                ELF32_ST_BIND(symtab[idx].st_info) == STB_GLOBAL &&
                ELF32_ST_TYPE(symtab[idx].st_info) == type &&
                !strcmp(strings + symtab[idx].st_name, var))
                goto found;
        } while (!(chains[idx++] & 1u));
    } else if (hashtab) {
        const unsigned int hash = elfHash(var);
        const Elf32_Word nbuckets = hashtab[0];
        const Elf32_Word *buckets = hashtab + 2;
        const Elf32_Word *chains = buckets + nbuckets;

        for (idx = buckets[hash % nbuckets]; idx; idx = chains[idx]) {
            if (ELF32_ST_BIND(symtab[idx].st_info) == STB_GLOBAL &&
                ELF32_ST_TYPE(symtab[idx].st_info) == type &&
                !strcmp(strings + symtab[idx].st_name, var))
                goto found;
        }
    }
    return nullptr;

found:
    return (void*) (symtab[idx].st_value + info->dlpi_addr);
}
