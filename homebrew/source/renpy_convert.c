#include <stdlib.h>
#include <string.h>

#include <zlib.h>

#ifdef __SWITCH__
#include <mbedtls/ecdsa.h>
#include <mbedtls/pk.h>
#include <mbedtls/sha1.h>
#include <switch.h>
#else
#include <sys/random.h>
#endif

#include "b64.h"
#include "renpy_convert.h"

#define SIGNATURES_ENTRY "signatures"

static void random_bytes(void *buf, size_t len)
{
#ifdef __SWITCH__
    randomGet(buf, len);
#else
    if (getrandom(buf, len, 0) != (ssize_t)len)
        memset(buf, 0x5a, len);
#endif
}

static int rng(void *unused, unsigned char *buf, size_t len)
{
    (void)unused;
    random_bytes(buf, len);
    return 0;
}

static uint16_t rd16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static bool is_zip(const uint8_t *d, size_t len) { return len >= 4 && memcmp(d, "PK\3\4", 4) == 0; }
static bool is_zlib(const uint8_t *d, size_t len) { return len >= 2 && d[0] == 0x78 && ((d[0] << 8 | d[1]) % 31) == 0; }

bool renpy_is_switch(const uint8_t *data, size_t len)
{
    if (len < RENPY_HEADER_LEN || data[0] != 1)
        return false;
    // Les trois dates : nanosecondes < 1e9
    for (int i = 0; i < 3; i++)
        if (rd64(data + 16 + 16 * i) >= 1000000000ULL)
            return false;
    return true;
}

uint64_t renpy_switch_mtime(const uint8_t *sw, size_t len)
{
    return renpy_is_switch(sw, len) ? rd64(sw + 8) : 0;
}

// ------------------------------------------------------------------ clé

bool renpy_load_keys(RenpyContext *ctx, const uint8_t *file, size_t len)
{
    memset(ctx, 0, sizeof(*ctx));
    if (!renpy_is_switch(file, len))
        return false;
    memcpy(ctx->header, file, RENPY_HEADER_LEN);
    ctx->has_template = true;

    const char *p = (const char *)file + RENPY_HEADER_LEN, *end = (const char *)file + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', end - p);
        if (!eol)
            eol = end;
        static const char tag[] = "signing-key ";
        if ((size_t)(eol - p) > sizeof(tag) - 1 && memcmp(p, tag, sizeof(tag) - 1) == 0) {
            const char *b = p + sizeof(tag) - 1;
            size_t n = strcspn(b, " \r\n");
            if (b + n > eol)
                n = eol - b;
            uint8_t *der;
            size_t der_len;
            if (b64_decode(b, n, &der, &der_len)) {
                if (der_len <= sizeof(ctx->key_der)) {
                    memcpy(ctx->key_der, der, der_len);
                    ctx->key_len = der_len;
                    ctx->has_key = true;
                }
                free(der);
            }
            if (ctx->has_key)
                break;
        }
        p = eol + 1;
    }
    return ctx->has_key;
}

// Ligne "signature <clé publique DER en base64> <r||s en base64>\n" comme Ren'Py (python-ecdsa)
static char *format_line(const uint8_t *pub, size_t pub_len, const uint8_t sig[64])
{
    char *line = malloc(16 + B64_ENCODED_LEN(pub_len) + B64_ENCODED_LEN(64));
    if (!line)
        return NULL;
    strcpy(line, "signature ");
    b64_encode(pub, pub_len, line + strlen(line));
    strcat(line, " ");
    b64_encode(sig, 64, line + strlen(line));
    strcat(line, "\n");
    return line;
}

#ifdef __SWITCH__
static char *sign_line(const RenpyContext *ctx, const uint8_t *data, size_t len)
{
    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);
    mbedtls_mpi r, s;
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);
    char *line = NULL;

    uint8_t hash[20], pub[160], sig[64];
    if (mbedtls_pk_parse_key(&pk, ctx->key_der, ctx->key_len, NULL, 0) != 0 ||
        mbedtls_pk_get_type(&pk) != MBEDTLS_PK_ECKEY)
        goto done;
    mbedtls_ecp_keypair *kp = mbedtls_pk_ec(pk);
    if (kp->grp.id != MBEDTLS_ECP_DP_SECP256R1 || mbedtls_sha1_ret(data, len, hash) != 0 ||
        mbedtls_ecdsa_sign_det_ext(&kp->grp, &r, &s, &kp->d, hash, sizeof(hash), MBEDTLS_MD_SHA1, rng, NULL) != 0 ||
        mbedtls_mpi_write_binary(&r, sig, 32) != 0 || mbedtls_mpi_write_binary(&s, sig + 32, 32) != 0)
        goto done;
    // Clé publique : python-ecdsa VerifyingKey.to_der() = SubjectPublicKeyInfo, point non compressé
    int pub_len = mbedtls_pk_write_pubkey_der(&pk, pub, sizeof(pub));
    if (pub_len > 0)
        line = format_line(pub + sizeof(pub) - pub_len, pub_len, sig);

done:
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&s);
    mbedtls_pk_free(&pk);
    return line;
}
#else
// Tests sur PC : la signature est fournie par le programme de test (OpenSSL)
char *renpy_test_sign(const uint8_t *key_der, size_t key_len, const uint8_t *data, size_t len, uint8_t *pub,
                      size_t *pub_len, uint8_t sig[64]);
static char *sign_line(const RenpyContext *ctx, const uint8_t *data, size_t len)
{
    uint8_t pub[160], sig[64];
    size_t pub_len = sizeof(pub);
    (void)rng;
    if (!renpy_test_sign(ctx->key_der, ctx->key_len, data, len, pub, &pub_len, sig))
        return NULL;
    return format_line(pub, pub_len, sig);
}
#endif

// ------------------------------------------------------------------ persistent (flux zlib)

// Décompresse le flux zlib en tête de `d`. *used = octets du flux (la signature suit).
static bool inflate_stream(const uint8_t *d, size_t len, bool raw, uint8_t **out, size_t *out_len, size_t *used)
{
    z_stream zs = {0};
    if (inflateInit2(&zs, raw ? -15 : 15) != Z_OK)
        return false;
    size_t cap = len * 4 + 1024, n = 0;
    uint8_t *buf = malloc(cap);
    zs.next_in = (Bytef *)d;
    zs.avail_in = len;
    int rc = Z_OK;
    while (buf && rc == Z_OK) {
        if (n == cap) {
            uint8_t *grown = realloc(buf, cap * 2);
            if (!grown)
                break;
            buf = grown;
            cap *= 2;
        }
        zs.next_out = buf + n;
        zs.avail_out = cap - n;
        rc = inflate(&zs, Z_NO_FLUSH);
        n = cap - zs.avail_out;
        if (rc == Z_BUF_ERROR && zs.avail_out == 0)
            rc = Z_OK;  // tampon plein : on l'agrandit
    }
    if (used)
        *used = zs.total_in;
    inflateEnd(&zs);
    if (rc != Z_STREAM_END) {
        free(buf);
        return false;
    }
    *out = buf;
    *out_len = n;
    return true;
}

// ------------------------------------------------------------------ save (zip)

typedef struct {
    const uint8_t *cd;     // entrée du répertoire central
    size_t cd_len;
    uint32_t local;        // position de l'en-tête local
    uint32_t span;         // octets de l'enregistrement local (jusqu'au suivant)
    const char *name;
    uint16_t name_len;
} ZipEntry;

#define ZIP_MAX_ENTRIES 32

static int parse_zip(const uint8_t *d, size_t len, ZipEntry *e, uint32_t *cd_start)
{
    if (len < 22)
        return -1;
    size_t eocd = len - 22;
    for (;; eocd--) {
        if (memcmp(d + eocd, "PK\5\6", 4) == 0)
            break;
        if (eocd == 0 || len - eocd > 22 + 65535)
            return -1;
    }
    int count = rd16(d + eocd + 10);
    uint32_t cd = rd32(d + eocd + 16), cd_size = rd32(d + eocd + 12);
    if (count > ZIP_MAX_ENTRIES || (size_t)cd + cd_size > eocd)
        return -1;
    size_t p = cd;
    for (int i = 0; i < count; i++) {
        if (p + 46 > eocd || memcmp(d + p, "PK\1\2", 4) != 0)
            return -1;
        size_t n = rd16(d + p + 28), m = rd16(d + p + 30), k = rd16(d + p + 32);
        e[i].cd = d + p;
        e[i].cd_len = 46 + n + m + k;
        e[i].local = rd32(d + p + 42);
        e[i].name = (const char *)d + p + 46;
        e[i].name_len = n;
        if (e[i].local >= cd)
            return -1;
        p += e[i].cd_len;
    }
    // Chaque enregistrement local va jusqu'au suivant (ou jusqu'au répertoire central)
    for (int i = 0; i < count; i++) {
        uint32_t next = cd;
        for (int j = 0; j < count; j++)
            if (e[j].local > e[i].local && e[j].local < next)
                next = e[j].local;
        e[i].span = next - e[i].local;
    }
    *cd_start = cd;
    return count;
}

static bool entry_is(const ZipEntry *e, const char *name)
{
    return e->name_len == strlen(name) && memcmp(e->name, name, e->name_len) == 0;
}

static bool read_entry(const uint8_t *d, const ZipEntry *e, uint8_t **out, size_t *out_len)
{
    const uint8_t *loc = d + e->local;
    if (e->span < 30 || memcmp(loc, "PK\3\4", 4) != 0)
        return false;
    size_t off = 30 + rd16(loc + 26) + rd16(loc + 28);
    uint32_t csize = rd32(e->cd + 20), usize = rd32(e->cd + 24);
    uint16_t method = rd16(e->cd + 10);
    if (off + csize > e->span)
        return false;
    if (method == 0) {
        *out = malloc(csize ? csize : 1);
        if (!*out)
            return false;
        memcpy(*out, loc + off, csize);
        *out_len = csize;
        return true;
    }
    if (method != 8 || !inflate_stream(loc + off, csize, true, out, out_len, NULL))
        return false;
    if (*out_len != usize || crc32(0, *out, *out_len) != rd32(e->cd + 16)) {
        free(*out);
        return false;
    }
    return true;
}

// Zip identique, sans entrée "signatures", puis avec `sig` (NULL : sans) en entrée non compressée
static bool rebuild_zip(const uint8_t *d, size_t len, const char *sig, uint8_t **out, size_t *out_len)
{
    ZipEntry e[ZIP_MAX_ENTRIES];
    uint32_t cd_start;
    int count = parse_zip(d, len, e, &cd_start);
    if (count <= 0)
        return false;

    size_t sig_len = sig ? strlen(sig) : 0, name_len = strlen(SIGNATURES_ENTRY);
    size_t cap = len + 2 * (46 + name_len) + sig_len + 64;
    uint8_t *o = malloc(cap);
    if (!o)
        return false;
    uint32_t offsets[ZIP_MAX_ENTRIES];
    size_t n = 0;
    for (int i = 0; i < count; i++) {
        if (entry_is(&e[i], SIGNATURES_ENTRY))
            continue;
        offsets[i] = n;
        memcpy(o + n, d + e[i].local, e[i].span);
        n += e[i].span;
    }
    uint32_t sig_off = n;
    uint32_t sig_crc = sig ? crc32(0, (const Bytef *)sig, sig_len) : 0;
    const uint8_t *ref = e[0].cd;  // date et attributs repris de la première entrée
    if (sig) {
        uint8_t *h = o + n;
        memset(h, 0, 30);
        memcpy(h, "PK\3\4", 4);
        wr16(h + 4, 20);
        memcpy(h + 10, ref + 12, 4);  // heure, date
        wr32(h + 14, sig_crc);
        wr32(h + 18, sig_len);
        wr32(h + 22, sig_len);
        wr16(h + 26, name_len);
        memcpy(h + 30, SIGNATURES_ENTRY, name_len);
        memcpy(h + 30 + name_len, sig, sig_len);
        n += 30 + name_len + sig_len;
    }

    uint32_t cd = n;
    int entries = 0;
    for (int i = 0; i < count; i++) {
        if (entry_is(&e[i], SIGNATURES_ENTRY))
            continue;
        memcpy(o + n, e[i].cd, e[i].cd_len);
        wr32(o + n + 42, offsets[i]);
        n += e[i].cd_len;
        entries++;
    }
    if (sig) {
        uint8_t *c = o + n;
        memset(c, 0, 46);
        memcpy(c, "PK\1\2", 4);
        memcpy(c + 4, ref + 4, 2);   // version de création
        wr16(c + 6, 20);
        memcpy(c + 12, ref + 12, 4);
        wr32(c + 16, sig_crc);
        wr32(c + 20, sig_len);
        wr32(c + 24, sig_len);
        wr16(c + 28, name_len);
        memcpy(c + 38, ref + 38, 4);  // attributs externes
        wr32(c + 42, sig_off);
        memcpy(c + 46, SIGNATURES_ENTRY, name_len);
        n += 46 + name_len;
        entries++;
    }
    uint8_t *eocd = o + n;
    memset(eocd, 0, 22);
    memcpy(eocd, "PK\5\6", 4);
    wr16(eocd + 8, entries);
    wr16(eocd + 10, entries);
    wr32(eocd + 12, n - cd);
    wr32(eocd + 16, cd);
    n += 22;
    *out = o;
    *out_len = n;
    return true;
}

static bool zip_log(const uint8_t *d, size_t len, uint8_t **log, size_t *log_len)
{
    ZipEntry e[ZIP_MAX_ENTRIES];
    uint32_t cd_start;
    int count = parse_zip(d, len, e, &cd_start);
    for (int i = 0; i < count; i++)
        if (entry_is(&e[i], "log"))
            return read_entry(d, &e[i], log, log_len);
    return false;
}

// ------------------------------------------------------------------ conversions

static void make_header(const RenpyContext *ctx, const uint8_t *existing, size_t existing_len, uint64_t now,
                        uint8_t h[RENPY_HEADER_LEN])
{
    if (existing && renpy_is_switch(existing, existing_len)) {
        memcpy(h, existing, RENPY_HEADER_LEN);  // même identifiant, même date de création
    } else {
        if (ctx->has_template)
            memcpy(h, ctx->header, 8);
        else
            memset(h, 0, 8);
        h[0] = 1;
        random_bytes(h + 1, 3);  // identifiant d'un fichier neuf : partie variable tirée au hasard
        wr64(h + 40, now);
        wr64(h + 48, 0);
    }
    wr64(h + 8, now);
    wr64(h + 16, 0);
    wr64(h + 24, now);
    wr64(h + 32, 0);
}

bool renpy_to_switch(const RenpyContext *ctx, const uint8_t *pc, size_t len, const uint8_t *existing,
                     size_t existing_len, uint64_t now, uint8_t **out, size_t *out_len)
{
    if (!ctx->has_key)
        return false;
    if (renpy_is_switch(pc, len)) {  // déjà au format Switch : on repart du contenu
        pc += RENPY_HEADER_LEN;
        len -= RENPY_HEADER_LEN;
    }
    uint8_t header[RENPY_HEADER_LEN];
    make_header(ctx, existing, existing_len, now, header);

    uint8_t *body = NULL, *plain = NULL;
    size_t body_len = 0, plain_len;
    char *sig = NULL;
    bool ok = false;

    if (is_zip(pc, len)) {
        if (!zip_log(pc, len, &plain, &plain_len) || !(sig = sign_line(ctx, plain, plain_len)) ||
            !rebuild_zip(pc, len, sig, &body, &body_len))
            goto done;
    } else if (is_zlib(pc, len)) {
        size_t stream_len;
        if (!inflate_stream(pc, len, false, &plain, &plain_len, &stream_len) ||
            !(sig = sign_line(ctx, plain, plain_len)))
            goto done;
        size_t sig_len = strlen(sig);
        body = malloc(stream_len + sig_len);
        if (!body)
            goto done;
        memcpy(body, pc, stream_len);  // signature d'origine (s'il y en avait une) remplacée
        memcpy(body + stream_len, sig, sig_len);
        body_len = stream_len + sig_len;
    } else {
        goto done;
    }

    *out = malloc(RENPY_HEADER_LEN + body_len);
    if (!*out)
        goto done;
    memcpy(*out, header, RENPY_HEADER_LEN);
    memcpy(*out + RENPY_HEADER_LEN, body, body_len);
    *out_len = RENPY_HEADER_LEN + body_len;
    ok = true;

done:
    free(body);
    free(plain);
    free(sig);
    return ok;
}

bool renpy_to_pc(const uint8_t *sw, size_t len, uint8_t **out, size_t *out_len)
{
    if (!renpy_is_switch(sw, len))
        return false;
    *out_len = len - RENPY_HEADER_LEN;
    *out = malloc(*out_len ? *out_len : 1);
    if (!*out)
        return false;
    memcpy(*out, sw + RENPY_HEADER_LEN, *out_len);
    return true;
}

// Zip : mêmes entrées (nom, CRC, taille) hors "signatures". Persistent : même pickle.
bool renpy_same_content(const uint8_t *sw, size_t sw_len, const uint8_t *pc, size_t pc_len)
{
    if (renpy_is_switch(sw, sw_len)) {
        sw += RENPY_HEADER_LEN;
        sw_len -= RENPY_HEADER_LEN;
    }
    if (renpy_is_switch(pc, pc_len)) {
        pc += RENPY_HEADER_LEN;
        pc_len -= RENPY_HEADER_LEN;
    }
    if (is_zip(sw, sw_len) && is_zip(pc, pc_len)) {
        ZipEntry a[ZIP_MAX_ENTRIES], b[ZIP_MAX_ENTRIES];
        uint32_t cd;
        int na = parse_zip(sw, sw_len, a, &cd), nb = parse_zip(pc, pc_len, b, &cd);
        if (na <= 0 || nb <= 0)
            return false;
        int matched = 0, wanted = 0;
        for (int i = 0; i < na; i++) {
            if (entry_is(&a[i], SIGNATURES_ENTRY))
                continue;
            wanted++;
            for (int j = 0; j < nb; j++)
                if (a[i].name_len == b[j].name_len && memcmp(a[i].name, b[j].name, a[i].name_len) == 0 &&
                    memcmp(a[i].cd + 16, b[j].cd + 16, 4) == 0 && memcmp(a[i].cd + 24, b[j].cd + 24, 4) == 0) {
                    matched++;
                    break;
                }
        }
        int nb_real = 0;
        for (int j = 0; j < nb; j++)
            nb_real += !entry_is(&b[j], SIGNATURES_ENTRY);
        return matched == wanted && wanted == nb_real;
    }
    if (is_zlib(sw, sw_len) && is_zlib(pc, pc_len)) {
        uint8_t *x, *y;
        size_t xl, yl;
        if (!inflate_stream(sw, sw_len, false, &x, &xl, NULL))
            return false;
        bool same = false;
        if (inflate_stream(pc, pc_len, false, &y, &yl, NULL)) {
            same = xl == yl && memcmp(x, y, xl) == 0;
            free(y);
        }
        free(x);
        return same;
    }
    return false;
}
