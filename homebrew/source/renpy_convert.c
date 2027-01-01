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

// Nouveau contenu (déjà compressé en deflate brut) d'une entrée du zip
typedef struct {
    const char *name;
    const uint8_t *data;
    uint32_t csize, usize, crc;
} ZipReplace;

// Zip identique, sans entrée "signatures", puis avec `sig` (NULL : sans) en entrée non compressée.
// `rep` (NULL : aucune) remplace le contenu d'une entrée.
static bool rebuild_zip(const uint8_t *d, size_t len, const char *sig, const ZipReplace *rep, uint8_t **out,
                        size_t *out_len)
{
    ZipEntry e[ZIP_MAX_ENTRIES];
    uint32_t cd_start;
    int count = parse_zip(d, len, e, &cd_start);
    if (count <= 0)
        return false;

    size_t sig_len = sig ? strlen(sig) : 0, name_len = strlen(SIGNATURES_ENTRY);
    size_t cap = len + 2 * (46 + name_len) + sig_len + 64 + (rep ? rep->csize : 0);
    uint8_t *o = malloc(cap);
    if (!o)
        return false;
    uint32_t offsets[ZIP_MAX_ENTRIES];
    size_t n = 0;
    for (int i = 0; i < count; i++) {
        if (entry_is(&e[i], SIGNATURES_ENTRY))
            continue;
        offsets[i] = n;
        if (rep && entry_is(&e[i], rep->name)) {
            // En-tête local refait : pas de descripteur de données ni de champ extra
            uint8_t *h = o + n;
            memcpy(h, d + e[i].local, 30);
            wr16(h + 6, rd16(h + 6) & ~0x0008);
            wr16(h + 8, 8);
            wr32(h + 14, rep->crc);
            wr32(h + 18, rep->csize);
            wr32(h + 22, rep->usize);
            wr16(h + 26, e[i].name_len);
            wr16(h + 28, 0);
            memcpy(h + 30, e[i].name, e[i].name_len);
            memcpy(h + 30 + e[i].name_len, rep->data, rep->csize);
            n += 30 + e[i].name_len + rep->csize;
            continue;
        }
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
        if (rep && entry_is(&e[i], rep->name)) {
            wr16(o + n + 8, rd16(o + n + 8) & ~0x0008);
            wr16(o + n + 10, 8);
            wr32(o + n + 16, rep->crc);
            wr32(o + n + 20, rep->csize);
            wr32(o + n + 24, rep->usize);
        }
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
            !rebuild_zip(pc, len, sig, NULL, &body, &body_len))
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

// ------------------------------------------------------------------ Ren'Py 8.3 -> 8.0 (pickle du log)

// Taille d'une instruction pickle (protocoles 0 à 4). 0 : inconnue ou tronquée.
static size_t pickle_op_len(const uint8_t *p, size_t left)
{
    if (!left)
        return 0;
    size_t n = 0;
    switch (p[0]) {
    // sans argument
    case 'N': case ')': case ']': case '}': case '(': case 'e': case 'a': case 'u': case 's': case 't':
    case '0': case '1': case '2': case 'b': case 'R': case '.': case 'o': case 'l': case 'd': case 'Q':
    case 0x81: case 0x85: case 0x86: case 0x87: case 0x88: case 0x89: case 0x8f: case 0x90: case 0x91:
    case 0x92: case 0x93: case 0x94:
        return 1;
    // argument de taille fixe
    case 0x80: case 'K': case 'q': case 'h': case 0x82: return left >= 2 ? 2 : 0;
    case 'M': case 0x83: return left >= 3 ? 3 : 0;
    case 'J': case 'r': case 'j': case 0x84: return left >= 5 ? 5 : 0;
    case 'G': case 0x95: return left >= 9 ? 9 : 0;
    // longueur puis données
    case 'U': case 'C': case 0x8c: case 0x8a:
        if (left < 2) return 0;
        n = 2 + p[1];
        return n <= left ? n : 0;
    case 'T': case 'X': case 'B': case 0x8b:
        if (left < 5) return 0;
        n = 5 + (size_t)rd32(p + 1);
        return n <= left ? n : 0;
    case 0x8d: case 0x8e:
        if (left < 9) return 0;
        n = 9 + (size_t)rd64(p + 1);
        return n <= left ? n : 0;
    // texte terminé par une fin de ligne (deux lignes pour GLOBAL et INST)
    case 'I': case 'L': case 'F': case 'S': case 'V': case 'P': case 'p': case 'g': case 'c': case 'i': {
        int lines = (p[0] == 'c' || p[0] == 'i') ? 2 : 1;
        for (n = 1; n < left && lines; n++)
            if (p[n] == '\n')
                lines--;
        return lines ? 0 : n;
    }
    }
    return 0;
}

typedef struct {
    const char *from, *to;
} Rename;

// Classes déplacées entre Ren'Py 8.0 (PC) et 8.3 (Switch), sous la forme "module\nnom\n"
static const Rename RENAMES[] = {
    {"renpy.display.scenelists\nSceneLists\n", "renpy.display.core\nSceneLists\n"},
    {"renpy.display.scenelists\nSceneListEntry\n", "renpy.display.core\nSceneListEntry\n"},
    {"renpy.display.displayable\nDisplayableArguments\n", "renpy.display.core\nDisplayableArguments\n"},
};
static const char SIGNATURE[] = "renpy.parameter\nSignature\n";
static const char PARAMINFO[] = "renpy.ast\nParameterInfo\n";

typedef struct {
    uint8_t *d;
    size_t n, cap;
} Buf;

static bool put(Buf *b, const void *data, size_t len)
{
    if (b->n + len > b->cap) {
        size_t cap = (b->n + len) * 2;
        uint8_t *grown = realloc(b->d, cap);
        if (!grown)
            return false;
        b->d = grown;
        b->cap = cap;
    }
    memcpy(b->d + b->n, data, len);
    b->n += len;
    return true;
}

static bool put_str(Buf *b, const char *s)  // BINUNICODE
{
    uint8_t h[5] = {'X'};
    wr32(h + 1, strlen(s));
    return put(b, h, 5) && put(b, s, strlen(s));
}

// Un ParameterInfo vide d'un Ren'Py 8.0 a aussi ces attributs : état "dict" ajouté à l'objet
static bool put_paraminfo_state(Buf *b)
{
    return put(b, "}(", 2) && put_str(b, "positional") && put(b, "]", 1) && put_str(b, "extrapos") &&
           put(b, "N", 1) && put_str(b, "extrakw") && put(b, "N", 1) && put(b, "u", 1);
}

// Réécrit le pickle du log d'une save Ren'Py 8.3 pour Ren'Py 8.0. false si un objet n'est pas
// convertible (paramètres non vides, instruction inconnue) : mieux vaut ne rien envoyer.
static bool downgrade_log(const uint8_t *d, size_t len, uint8_t **out, size_t *out_len)
{
    if (len < 2 || d[0] != 0x80 || d[1] != 2)
        return false;
    Buf b = {0};
    size_t pos = 0;
    uint8_t recent[6] = {0};  // dernières instructions, pour reconnaître la création d'une Signature
    bool pending_sig = false;
    bool ok = true;
    while (ok && pos < len) {
        size_t n = pickle_op_len(d + pos, len - pos);
        if (!n) {
            ok = false;
            break;
        }
        uint8_t op = d[pos];
        if (op == 'c') {
            const char *body = (const char *)d + pos + 1;
            size_t body_len = n - 1;
            const char *to = NULL;
            if (body_len == strlen(SIGNATURE) && memcmp(body, SIGNATURE, body_len) == 0) {
                to = PARAMINFO;
                pending_sig = true;
            } else if (body_len > 16 && memcmp(body, "renpy.parameter\n", 16) == 0) {
                ok = false;  // Parameter : signature non vide, pas d'équivalent simple
                break;
            }
            for (size_t k = 0; !to && k < sizeof(RENAMES) / sizeof(RENAMES[0]); k++)
                if (body_len == strlen(RENAMES[k].from) && memcmp(body, RENAMES[k].from, body_len) == 0)
                    to = RENAMES[k].to;
            ok = to ? put(&b, "c", 1) && put(&b, to, strlen(to)) : put(&b, d + pos, n);
        } else if (op == 'N' && pending_sig) {
            // Attendu : GLOBAL, PUT, EMPTY_TUPLE, NEWOBJ, PUT, puis l'état dict (None)
            // recent[0] = instruction précédente, recent[4] = celle d'il y a cinq instructions
            bool is_put1 = recent[3] == 'q' || recent[3] == 'r' || recent[3] == 0x94;
            bool is_put2 = recent[0] == 'q' || recent[0] == 'r' || recent[0] == 0x94;
            if (recent[4] == 'c' && is_put1 && recent[2] == ')' && recent[1] == 0x81 && is_put2)
                ok = put_paraminfo_state(&b);
            else
                ok = false;
            pending_sig = false;
        } else {
            ok = put(&b, d + pos, n);
        }
        memmove(recent + 1, recent, sizeof(recent) - 1);
        recent[0] = op;
        pos += n;
        if (op == '.')
            break;
    }
    if (!ok || pending_sig || pos != len) {
        free(b.d);
        return false;
    }
    *out = b.d;
    *out_len = b.n;
    return true;
}

static bool deflate_raw(const uint8_t *in, size_t len, uint8_t **out, size_t *out_len)
{
    z_stream zs = {0};
    if (deflateInit2(&zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
    size_t cap = deflateBound(&zs, len);
    *out = malloc(cap);
    bool ok = false;
    if (*out) {
        zs.next_in = (Bytef *)in;
        zs.avail_in = len;
        zs.next_out = *out;
        zs.avail_out = cap;
        ok = deflate(&zs, Z_FINISH) == Z_STREAM_END;
        *out_len = zs.total_out;
    }
    deflateEnd(&zs);
    if (!ok) {
        free(*out);
        *out = NULL;
    }
    return ok;
}

bool renpy_to_pc(const uint8_t *sw, size_t len, uint8_t **out, size_t *out_len)
{
    if (!renpy_is_switch(sw, len))
        return false;
    const uint8_t *body = sw + RENPY_HEADER_LEN;
    size_t body_len = len - RENPY_HEADER_LEN;

    if (!is_zip(body, body_len)) {  // persistent : le PC ignore la signature qui suit le flux zlib
        *out_len = body_len;
        *out = malloc(body_len ? body_len : 1);
        if (!*out)
            return false;
        memcpy(*out, body, body_len);
        return true;
    }

    // Save : log réécrit pour Ren'Py 8.0, entrée "signatures" retirée
    uint8_t *log = NULL, *pc_log = NULL, *packed = NULL;
    size_t log_len, pc_log_len, packed_len;
    bool ok = zip_log(body, body_len, &log, &log_len) && downgrade_log(log, log_len, &pc_log, &pc_log_len) &&
              deflate_raw(pc_log, pc_log_len, &packed, &packed_len);
    if (ok) {
        ZipReplace rep = {"log", packed, packed_len, pc_log_len, crc32(0, pc_log, pc_log_len)};
        ok = rebuild_zip(body, body_len, NULL, &rep, out, out_len);
    }
    free(log);
    free(pc_log);
    free(packed);
    return ok;
}

// Zip : mêmes entrées (nom, CRC, taille) hors "signatures". Persistent : même pickle.
static bool same_content_raw(const uint8_t *sw, size_t sw_len, const uint8_t *pc, size_t pc_len);

// Une save Switch (Ren'Py 8.3) est comparée à sa version convertie pour le PC
bool renpy_same_content(const uint8_t *sw, size_t sw_len, const uint8_t *pc, size_t pc_len)
{
    uint8_t *conv;
    size_t conv_len;
    if (renpy_is_switch(sw, sw_len) && is_zip(sw + RENPY_HEADER_LEN, sw_len - RENPY_HEADER_LEN) &&
        renpy_to_pc(sw, sw_len, &conv, &conv_len)) {
        bool same = same_content_raw(conv, conv_len, pc, pc_len);
        free(conv);
        if (same)
            return true;
    }
    return same_content_raw(sw, sw_len, pc, pc_len);
}

static bool same_content_raw(const uint8_t *sw, size_t sw_len, const uint8_t *pc, size_t pc_len)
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
