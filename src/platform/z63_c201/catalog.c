#include "storage_paths.h"
#include "catalog.h"
#include "sdk.h"
#include "../../card_boot_native.h"
#include "fenestra_port_card_shim.h"
#include "fenestra_services.h"
#include "port.h"
#include "../../../core/extension_gate/z63_feature_catalog.h"

extern int fx_card_port_boot_aborted(void);
extern int fx_card_port_card_mounted(void);
extern uint32_t fx_z63_directory_open(const char *, int32_t *);
extern uint32_t fx_z63_directory_next(int32_t, void *);
extern uint32_t fx_z63_directory_close(int32_t);

typedef struct {
    int32_t directory;
    int uncertain;
    int phase;
    uint32_t entries_seen;
} Catalog;

static _Atomic int s_uses_fallback;

int fx_z63_catalog_uses_fallback(void) {
    return atomic_load_explicit(&s_uses_fallback, memory_order_acquire);
}

static void mark(uint32_t value) {
    FxZ63PortState *state = fx_z63_port_state();
    if (state) atomic_store_explicit(&state->maintenance_ticks, value, memory_order_release);
}

static FxResult open_dir_path(Catalog *catalog, const char *dir_path) {
    mark(0x200u);
    uint32_t status = fx_z63_directory_open(dir_path, &catalog->directory);
    mark(0x201u | ((uint32_t)catalog->directory << 16));
    if (status && catalog->directory >= 0) {
        catalog->uncertain = 1;
        return FX_CLOSE;
    }
    if (status == UINT32_C(0x80000010)) return FX_EMPTY;
    return status || catalog->directory < 0 ? FX_IO : FX_OK;
}

static FxResult open_directory(void *context) {
    Catalog *catalog = context;
    if (fx_card_port_boot_aborted()) return FX_INTERRUPTED;
    catalog->phase = 0;
    catalog->entries_seen = 0u;
    FxResult r = open_dir_path(catalog, FX_Z63_PLUGIN_DIR);
    if (r == FX_OK || r == FX_CLOSE || r == FX_INTERRUPTED) {
        if (r == FX_OK) atomic_store_explicit(&s_uses_fallback, 0, memory_order_release);
        return r;
    }
    catalog->phase = 1;
    catalog->directory = -1;
    r = open_dir_path(catalog, FX_Z63_PLUGIN_FALLBACK_DIR);
    if (r == FX_OK) atomic_store_explicit(&s_uses_fallback, 1, memory_order_release);
    return r;
}

static uint32_t read_u32(const uint8_t *data) {
    return (uint32_t)data[0] | (uint32_t)data[1] << 8 | (uint32_t)data[2] << 16 | (uint32_t)data[3] << 24;
}

static FxResult next_directory(void *context, FxModuleDirectoryEntry *entry) {
    Catalog *catalog = context;
    if (catalog->uncertain) return FX_CLOSE;
    if (fx_card_port_boot_aborted()) return FX_INTERRUPTED;
    uint8_t raw[0x220] __attribute__((aligned(8))) = {0};
    mark(0x210u);
    uint32_t status = fx_z63_directory_next(catalog->directory, raw);
    mark(0x211u | (status & 0x00ffffffu));
    if (status == UINT32_C(0x80000030)) {
        if (catalog->phase == 0 && catalog->entries_seen == 0u) {
            if (fx_z63_directory_close(catalog->directory)) {
                catalog->uncertain = 1;
                return FX_CLOSE;
            }
            catalog->phase = 1;
            catalog->directory = -1;
            FxResult fr = open_dir_path(catalog, FX_Z63_PLUGIN_FALLBACK_DIR);
            if (fr != FX_OK) return fr;
            atomic_store_explicit(&s_uses_fallback, 1, memory_order_release);
            mark(0x210u);
            status = fx_z63_directory_next(catalog->directory, raw);
            mark(0x211u | (status & 0x00ffffffu));
            if (status == UINT32_C(0x80000030)) return FX_EMPTY;
            if (status) return FX_IO;
        } else {
            return FX_EMPTY;
        }
    }
    if (status) return FX_IO;
    ++catalog->entries_seen;
    fx_port_translate_module_dirent(raw);
    entry->attributes = raw[0x20e];
    entry->bytes = (uint64_t)read_u32(raw + 0x218) | (uint64_t)read_u32(raw + 0x21c) << 32;
    int long_name = raw[14] || raw[15];
    uint32_t limit = long_name ? sizeof(entry->name) : 13u;
    for (uint32_t i = 0; i < limit; ++i) {
        uint32_t ch = long_name ? (uint32_t)raw[14u + 2u*i] | (uint32_t)raw[15u + 2u*i] << 8 : raw[i];
        if (!ch) return FX_OK;
        if (ch > 127u) break;
        entry->name[i] = fx_port_ascii_lower((char)ch);
    }
    entry->name[0] = 0;
    return FX_OK;
}

static FxResult close_directory(void *context) {
    Catalog *catalog = context;
    if (fx_z63_directory_close(catalog->directory)) catalog->uncertain = 1;
    return catalog->uncertain ? FX_CLOSE : FX_OK;
}

static FxResult read_package(void *context, const char *name, uint8_t *out, uint32_t capacity, uint32_t *bytes) {
    Catalog *catalog = context;
    *bytes = 0u;
    if (catalog->uncertain) return FX_CLOSE;
    if (fx_card_port_boot_aborted()) return FX_INTERRUPTED;
    if (!fx_service_name(name, 32u, 1)) return FX_ARGUMENT;
    mark(0x220u);
    int32_t fd = -1;
    if (catalog->phase == 0) {
        char path[64] = FX_Z63_PLUGIN_PREFIX;
        for (uint32_t i = 0; name[i]; ++i) path[FX_Z63_NAME_OFFSET + i] = name[i];
        fd = fx_card_boot_open(0, path, FX_TEXT_READ);
    }
    if (fd < 0) {
        char fallback[64] = FX_Z63_PLUGIN_FALLBACK_PREFIX;
        for (uint32_t i = 0; name[i]; ++i) fallback[FX_Z63_FALLBACK_NAME_OFFSET + i] = name[i];
        fd = fx_card_boot_open(0, fallback, FX_TEXT_READ);
    }
    mark(0x221u | ((uint32_t)fd << 16));
    if (fd < 0) return FX_IO;
    FxResult result = FX_OK;
    for (uint32_t calls = 0; *bytes < capacity; ++calls) {
        if (calls == FX_READ_CALL_LIMIT) {
            result = FX_BUDGET;
            break;
        }
        uint32_t chunk = capacity - *bytes, actual = 0u;
        if (chunk > 65536u) chunk = 65536u;
        if (fx_card_port_boot_aborted()) {
            result = FX_INTERRUPTED;
            break;
        }
        if (fx_card_boot_read_native(0, fd, out + *bytes, chunk, &actual) || actual > chunk) {
            result = FX_IO;
            break;
        }
        *bytes += actual;
        if (!actual) break;
    }
    if (fx_card_boot_close(0, fd)) {
        catalog->uncertain = 1;
        return FX_CLOSE;
    }
    return result;
}

FxResult fx_z63_catalog_collect(FxModuleInventory *inventory) {
    if (!inventory) return FX_ARGUMENT;
    if (fx_card_port_boot_aborted()) return FX_INTERRUPTED;
    if (!fx_card_port_card_mounted()) return FX_TIMEOUT;
    Catalog catalog = {.directory = -1};
    const FxModuleDirectory io = {&catalog, open_directory, next_directory, close_directory, read_package};
    uint8_t scratch[FX_MODULE_HEADER + 1u];
    /* Header-only preflight per package; the worker's single-pass load still
     * verifies the embedded body SHA-256 before anything executes. */
    FxResult result = fx_modules_discover_preflight(&io, fx_z63_sdk_platform()->module_identity, FX_Z63_SDK_CAPS,
                                                    scratch, sizeof(scratch), inventory,
                                                    (FxIndexMemory){0, fx_card_boot_allocate, fx_card_boot_release});
    return catalog.uncertain ? FX_CLOSE : result;
}

FxResult fx_z63_catalog_scan(uint32_t *el0_count) {
    if (!el0_count) return FX_ARGUMENT;
    *el0_count = 0u;
    FxModuleInventory inventory = {0};
    FxResult result = fx_z63_catalog_collect(&inventory);
    if (result == FX_OK)
        *el0_count = inventory.count;
    fx_modules_destroy(&inventory);
    return result;
}

static int manifest_read(const char *file, char *out, uint32_t cap);
static int manifest_string(const char *json, uint32_t len, const char *key, char *out, uint32_t cap);
static int manifest_verify(const char *file, const uint8_t digest[32]);

FxResult fx_z63_catalog_verify(const char *file, uint32_t *bytes, uint8_t digest[32]) {
    if (!file || !bytes || !digest || !fx_service_name(file, FX_MODULE_FILE_BYTES, 1)) return FX_ARGUMENT;
    if (fx_card_port_boot_aborted()) return FX_INTERRUPTED;
    if (!fx_card_port_card_mounted()) return FX_TIMEOUT;
    Catalog catalog = {.directory = -1};
    const FxModuleDirectory io = {&catalog, open_directory, next_directory, close_directory, read_package};
    FxResult result = open_directory(&catalog);
    if (result != FX_OK) return result;
    uint64_t size = 0u;
    int found = 0;
    for (;;) {
        FxModuleDirectoryEntry entry = {0};
        result = next_directory(&catalog, &entry);
        if (result != FX_OK) break;
        /* Both names are already lower-cased ASCII 8.3 by next_directory. */
        for (uint32_t i = 0u;; ++i) {
            if (entry.name[i] != file[i]) break;
            if (!entry.name[i]) { size = entry.bytes; found = 1; break; }
        }
        if (found) break;
    }
    FxResult closed = close_directory(&catalog);
    if (!found) return result != FX_OK ? result : closed;
    if (!size) return FX_INTEGRITY;
    FxModule module;
    result = fx_module_directory_inspect(&io, file, size, fx_z63_sdk_platform()->module_identity, FX_Z63_SDK_CAPS,
                                         (FxIndexMemory){0, fx_card_boot_allocate, fx_card_boot_release},
                                         0, 0u, &module, digest);
    if (result == FX_OK && (module.entry_abi != FX_MODULE_ENTRY_SERVICES ||
                            (module.required_capabilities & ~(uint64_t)FX_Z63_SDK_CAPS)))
        result = FX_CAPABILITY;
    if (result == FX_OK && !manifest_verify(file, digest))
        result = FX_INTEGRITY;
    if (result == FX_OK) *bytes = (uint32_t)size;
    return result;
}

/* ---- Boot-time feature -> package mapping -------------------------------
 * A feature switched off at boot must not start a worker, yet enabling it
 * later must load the right package. The catalog carries the Port feature
 * ids; the package manifest carries switch/feature/package ids and the
 * provider services it requires. Match them without executing the package;
 * ambiguity leaves the mapping empty and the boot path fails open to
 * starting the worker as before. */
static uint32_t name_lower(char *dst, uint32_t cap, const uint8_t *src, uint32_t n) {
    uint32_t m = 0u;
    for (uint32_t i = 0u; i < n && src[i]; ++i) {
        char c = (char)src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if (c < 0x21 || c > 0x7e) return 0u;
        if (m + 1u < cap) dst[m++] = c;
    }
    dst[m] = 0;
    return m;
}

/* Stock directory_next returns only the 8.3 short name at raw[0..12]: the
 * dotted, NUL-terminated lowercase-able form ("FALSEC~1.JSO"). Some builds
 * return the raw 11-byte SFN ("FALSEC~1JSO") instead; accept both. */
static uint32_t dirent_short_name(const uint8_t *raw, char *name, uint32_t cap) {
    if (raw[8] == '.') return name_lower(name, cap, raw, 12u);
    char base[9], ext[4];
    uint32_t bn = name_lower(base, sizeof(base), raw, 8u);
    uint32_t en = name_lower(ext, sizeof(ext), raw + 8u, 3u);
    while (bn && base[bn - 1u] == ' ') base[--bn] = 0;
    while (en && ext[en - 1u] == ' ') ext[--en] = 0;
    if (!bn || bn + en + 2u > cap) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < bn; ++i) name[n++] = base[i];
    if (en) {
        name[n++] = '.';
        for (uint32_t i = 0u; i < en; ++i) name[n++] = ext[i];
    }
    name[n] = 0;
    return n;
}

/* FAT32 assigns "<first alnum chars of stem>~N.<3-char ext>" to long names;
 * the exact numeric tail is chosen by the filesystem, so match the usable
 * stem prefix and let the JSON "file" field confirm identity. */
static uint32_t alias_prefix(const char *stem, uint32_t slen, char out[6]) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < slen && stem[i] && n < 6u; ++i) {
        char c = stem[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[n++] = c;
    }
    return n;
}

static int manifest_alias_candidate(const char *name, uint32_t n, const char *stem,
                                    uint32_t slen, const char *wanted, uint32_t wn) {
    if (n + 1u == wn) {
        uint32_t i = 0u;
        while (i < n && name[i] == wanted[i]) ++i;
        if (i == n) return 1;
    }
    uint32_t dot = n;
    while (dot && name[dot - 1u] != '.') --dot;
    if (!dot) return 0;
    const char *ext = name + dot;
    uint32_t elen = n - dot;
    if (!((elen == 3u && ext[0] == 'j' && ext[1] == 's' && ext[2] == 'o') ||
          (elen == 4u && ext[0] == 'j' && ext[1] == 's' && ext[2] == 'o' && ext[3] == 'n')))
        return 0;
    char ap[6];
    uint32_t an = alias_prefix(stem, slen, ap);
    if (!an || dot - 1u < an) return 0;
    for (uint32_t i = 0u; i < an; ++i) if (name[i] != ap[i]) return 0;
    return 1;
}

static int manifest_declares(const char *json, uint32_t len, const char *file) {
    char declared[FX_MODULE_FILE_BYTES];
    if (!manifest_string(json, len, "file", declared, sizeof(declared))) return 0;
    uint32_t i = 0u;
    for (; file[i] && declared[i]; ++i) {
        char a = declared[i], b = file[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return 0;
    }
    return !file[i] && !declared[i];
}

static int manifest_fill(int32_t fd, char *out, uint32_t cap) {
    uint32_t total = 0u;
    int ok = 1;
    while (total + 1u < cap) {
        uint32_t chunk = 0u;
        if (fx_card_boot_read_native(0, fd, out + total, cap - total - 1u, &chunk) || !chunk) break;
        total += chunk;
    }
    if (fx_card_boot_close(0, fd)) ok = 0;
    if (!ok) return 0;
    out[total] = 0;
    return (int)total;
}

static int manifest_read(const char *file, char *out, uint32_t cap) {
    if (!file || !out || cap < 8u) return 0;
    uint32_t stem = 0u;
    while (stem + 1u < FX_MODULE_FILE_BYTES && file[stem] && file[stem] != '.') ++stem;
    if (!stem) return 0;
    static const char suffix[] = ".manifest.json";
    char wanted[FX_MODULE_FILE_BYTES + sizeof(suffix)];
    uint32_t wn = 0u;
    for (uint32_t i = 0u; i < stem; ++i) {
        char c = file[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        wanted[wn++] = c;
    }
    for (uint32_t i = 0u; i < sizeof(suffix); ++i) wanted[wn++] = suffix[i];
    int32_t fd = -1;
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        char path[72];
        uint32_t at = 0u;
        const char *prefix = attempt == 0u ? FX_Z63_PLUGIN_PREFIX : FX_Z63_PLUGIN_FALLBACK_PREFIX;
        for (; prefix[at] && at + 1u < sizeof(path); ++at) path[at] = prefix[at];
        if (at + stem + sizeof(suffix) >= sizeof(path)) continue;
        for (uint32_t i = 0u; i < stem; ++i) path[at++] = file[i];
        for (uint32_t i = 0u; i < sizeof(suffix); ++i) path[at++] = suffix[i]; /* includes NUL */
        mark(0x240u);
        fd = fx_card_boot_open(0, path, FX_TEXT_READ);
        if (fd >= 0) break;
    }
    if (fd >= 0) {
        int total = manifest_fill(fd, out, cap);
        if (total > 0 && manifest_declares(out, (uint32_t)total, file)) return total;
    }
    /* Some stock builds reject a long path at open(). Enumerate the card
     * directory, match the manifest's 8.3 alias (or an exposed LFN), open it
     * by that name, and accept only the JSON that declares this package. */
    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        const char *dir_path = attempt == 0u ? FX_Z63_PLUGIN_DIR : FX_Z63_PLUGIN_FALLBACK_DIR;
        const char *prefix = attempt == 0u ? FX_Z63_PLUGIN_PREFIX : FX_Z63_PLUGIN_FALLBACK_PREFIX;
        int32_t dfd = -1;
        if (fx_z63_directory_open(dir_path, &dfd) || dfd < 0) continue;
        int result = 0;
        for (uint32_t entry = 0u; entry < 512u && !result; ++entry) {
            uint8_t raw[0x220] __attribute__((aligned(8))) = {0};
            if (fx_z63_directory_next(dfd, raw)) break;
            if (raw[0x20e] & 0x18u) continue; /* directory or volume label */
            char short_name[16];
            uint32_t sn = dirent_short_name(raw, short_name, sizeof(short_name));
            if (!sn) continue;
            int candidate = manifest_alias_candidate(short_name, sn, file, stem, wanted, wn);
            if (!candidate && (raw[14] || raw[15])) {
                char lfn[80];
                uint32_t ln = 0u;
                for (; ln + 1u < sizeof(lfn); ++ln) {
                    uint32_t ch = (uint32_t)raw[14u + 2u * ln] | (uint32_t)raw[15u + 2u * ln] << 8;
                    if (!ch) break;
                    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
                    if (ch < 0x21u || ch > 0x7eu) { ln = 0u; break; }
                    lfn[ln] = (char)ch;
                }
                lfn[ln] = 0;
                if (ln + 1u == wn) {
                    uint32_t i = 0u;
                    while (i < ln && lfn[i] == wanted[i]) ++i;
                    candidate = i == ln;
                }
            }
            if (!candidate) continue;
            char path[72];
            uint32_t at = 0u;
            for (; prefix[at] && at + 1u < sizeof(path); ++at) path[at] = prefix[at];
            if (at + sn + 1u > sizeof(path)) continue;
            for (uint32_t i = 0u; i < sn; ++i) path[at++] = short_name[i];
            path[at] = 0;
            int32_t cfd = fx_card_boot_open(0, path, FX_TEXT_READ);
            if (cfd < 0) continue;
            int total = manifest_fill(cfd, out, cap);
            if (total > 0 && manifest_declares(out, (uint32_t)total, file)) result = total;
        }
        (void)fx_z63_directory_close(dfd);
        if (result) return result;
    }
    return 0;
}

static int manifest_string(const char *json, uint32_t len, const char *key, char *out, uint32_t cap) {
    uint32_t klen = 0u;
    while (key[klen]) ++klen;
    if (!json || !key || !out || !cap) return 0;
    for (uint32_t i = 0u; i + klen + 2u <= len; ++i) {
        if (json[i] != '"') continue;
        uint32_t k = 0u;
        while (k < klen && json[i + 1u + k] == key[k]) ++k;
        if (k != klen || json[i + 1u + k] != '"') continue;
        uint32_t j = i + klen + 2u;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
        if (j >= len || json[j] != ':') continue;
        ++j;
        while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
        if (j >= len || json[j] != '"') continue;
        ++j;
        uint32_t n = 0u;
        while (j < len && json[j] != '"') {
            if (json[j] == '\\' || n + 1u >= cap) return 0;
            out[n++] = json[j++];
        }
        if (j >= len) return 0;
        out[n] = 0;
        return n > 0u;
    }
    return 0;
}

static uint32_t hex_nibble(char c) {
    if (c >= '0' && c <= '9') return (uint32_t)(c - '0');
    if (c >= 'a' && c <= 'f') return (uint32_t)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F') return (uint32_t)(c - 'A' + 10);
    return 16u;
}

static int same_text(const char *a, const char *b) {
    if (!a || !b) return 0;
    uint32_t i = 0u;
    while (a[i] && a[i] == b[i]) ++i;
    return a[i] == b[i];
}

static int semver_valid(const char *s) {
    uint32_t parts = 0u, digits = 0u;
    for (uint32_t i = 0u; s && s[i]; ++i) {
        char c = s[i];
        if (c >= '0' && c <= '9') {
            ++digits;
            continue;
        }
        if (c != '.' || !digits) return 0;
        ++parts;
        digits = 0u;
    }
    return digits && parts == 2u;
}

/* A replacement must ship its manifest too: the signed-in-card file hash
 * and version are checked before the running copy is stopped. */
static int manifest_verify(const char *file, const uint8_t digest[32]) {
    static char manifest[4096];
    char value[80], schema[40], version[40], declared[FX_MODULE_FILE_BYTES];
    if (!manifest_read(file, manifest, (uint32_t)sizeof(manifest))) return 0;
    uint32_t len = 0u;
    while (manifest[len]) ++len;
    if (!manifest_string(manifest, len, "schema", schema, sizeof(schema)) ||
        !same_text(schema, "fenestra.module-manifest/v1") ||
        !manifest_string(manifest, len, "version", version, sizeof(version)) ||
        !semver_valid(version) ||
        !manifest_string(manifest, len, "file", declared, sizeof(declared)) ||
        !same_text(declared, file) ||
        !manifest_string(manifest, len, "sha256", value, sizeof(value)))
        return 0;
    uint32_t at = 0u;
    while (value[at]) ++at;
    if (at != 64u) return 0;
    for (uint32_t i = 0u; i < 32u; ++i) {
        uint32_t hi = hex_nibble(value[2u * i]), lo = hex_nibble(value[2u * i + 1u]);
        if (hi > 15u || lo > 15u || (uint8_t)((hi << 4) | lo) != digest[i]) return 0;
    }
    return 1;
}

static uint32_t norm_id(const char *in, char *out, uint32_t cap) {
    uint32_t n = 0u;
    if (!in || !out || cap < 2u) return 0u;
    for (uint32_t i = 0u; in[i] && n + 1u < cap; ++i) {
        char c = in[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) out[n++] = c;
    }
    out[n] = 0;
    return n;
}

static int ends_with(const char *s, uint32_t slen, const char *suffix, uint32_t flen) {
    if (flen > slen) return 0;
    for (uint32_t i = 0u; i < flen; ++i)
        if (s[slen - flen + i] != suffix[i]) return 0;
    return 1;
}

static int starts_with(const char *s, uint32_t slen, const char *prefix, uint32_t plen) {
    if (plen > slen) return 0;
    for (uint32_t i = 0u; i < plen; ++i)
        if (s[i] != prefix[i]) return 0;
    return 1;
}

static int name_matches(const char *cand, uint32_t clen, const char *cat, uint32_t alen) {
    if (!clen || !alen) return 0;
    if (clen == alen) return ends_with(cand, clen, cat, alen);
    if (clen >= 6u && ends_with(cand, clen, cat, alen)) return 1;
    if (alen >= 6u && ends_with(cat, alen, cand, clen)) return 1;
    if (clen >= 6u && alen >= clen && starts_with(cat, alen, cand, clen)) return 1;
    if (alen >= 6u && clen >= alen && starts_with(cand, clen, cat, alen)) return 1;
    return 0;
}

uint32_t fx_z63_catalog_feature_for_file(const char *file) {
    static char manifest[4096];
    static char value[64];
    if (!file) return 0u;
    if (!manifest_read(file, manifest, (uint32_t)sizeof(manifest))) return 0u;
    uint32_t len = 0u;
    while (manifest[len]) ++len;
    char cand[5][48];
    uint32_t clen[5] = {0};
    uint32_t nc = 0u;
    char stem[FX_MODULE_FILE_BYTES + 1u];
    uint32_t sl = 0u;
    while (file[sl] && file[sl] != '.' && sl < FX_MODULE_FILE_BYTES) {
        stem[sl] = file[sl];
        ++sl;
    }
    stem[sl] = 0;
    if (len) clen[nc] = norm_id(stem, cand[nc], sizeof(cand[nc])), ++nc;
    static const char *const keys[4] = {"package_id", "feature_id", "id", "file"};
    for (uint32_t k = 0u; k < 4u; ++k) {
        if (!manifest_string(manifest, len, keys[k], value, sizeof(value))) continue;
        if ((clen[nc] = norm_id(value, cand[nc], sizeof(cand[nc])))) ++nc;
        if (k == 1u) {
            const char *dot = 0;
            for (const char *p = value; *p; ++p) if (*p == '.') dot = p;
            if (dot && dot[1] && nc < 5u) {
                uint32_t n = norm_id(dot + 1, cand[nc], sizeof(cand[nc]));
                if (n) {
                    clen[nc] = n;
                    ++nc;
                }
            }
        }
        if (nc >= 5u) break;
    }
    size_t count = 0u;
    const z63_extension_desc_t *catalog = z63_feature_catalog(&count);
    uint32_t found = 0u, found_rank = 0u;
    for (size_t i = 0u; catalog && i < count; ++i) {
        char cat[48];
        uint32_t alen = norm_id(catalog[i].id, cat, sizeof(cat));
        for (uint32_t c = 0u; c < nc && c < 5u; ++c) {
            if (!name_matches(cand[c], clen[c], cat, alen)) continue;
            uint32_t rank = clen[c] == alen ? 3u : (ends_with(cand[c], clen[c], cat, alen) ? 2u : 1u);
            if (!found || rank > found_rank) {
                found = catalog[i].id_code;
                found_rank = rank;
            } else if (found != catalog[i].id_code && rank == found_rank) {
                return 0u; /* ambiguous: fail safe to the boot-start path */
            }
        }
    }
    if (found) return found;
    /* Provider capability match is a second pass only when the ids did not
     * identify a unique catalog feature (e.g. gyro_gcsv vs gyroside). */
    for (size_t i = 0u; catalog && i < count; ++i) {
        const char *provider = catalog[i].provider;
        if (!provider || !provider[0]) continue;
        uint32_t plen = 0u;
        while (provider[plen]) ++plen;
        if (plen + 2u > len) continue;
        int hit = 0;
        for (uint32_t at = 0u; at + plen + 2u <= len; ++at) {
            if (manifest[at] != '"' || manifest[at + plen + 1u] != '"') continue;
            uint32_t k = 0u;
            while (k < plen && manifest[at + 1u + k] == provider[k]) ++k;
            if (k == plen) { hit = 1; break; }
        }
        if (!hit) continue;
        if (found && found != catalog[i].id_code) return 0u;
        found = catalog[i].id_code;
    }
    return found;
}
