#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Jeux Ren'Py portés sur Switch (converter = renpy_switch), vu sur Slay the Princess :
//
// - Chaque fichier de la save Switch commence par un en-tête de 56 octets ajouté par le
//   portage (la save Switch ne garde pas de dates) : 8 octets d'identifiant (le premier vaut 1),
//   puis trois dates (secondes, nanosecondes) sur 8 + 8 octets. Le fichier Ren'Py suit tel quel.
// - Ren'Py 8.1+ signe ses fichiers (ECDSA P-256, SHA-1, clé "signing-key" de
//   tokens/security_keys.txt) : entrée "signatures" dans le zip d'une save, texte ajouté après
//   le flux zlib de "persistent". Sans signature valide, la Switch ignore le persistent et
//   demande confirmation avant de charger une save.
//
// Vers la Switch : en-tête ajouté + signature refaite avec la clé de la console.
// Vers le PC : en-tête retiré (le PC ignore la signature) ; pour une save, le pickle du log est
// réécrit pour Ren'Py 8.0 (classes déplacées depuis, Signature vide -> ParameterInfo) et l'entrée
// "signatures" retirée. Une save d'origine PC retrouve ainsi exactement son fichier PC.

#define RENPY_HEADER_LEN 56

typedef struct {
    bool has_key;
    uint8_t key_der[256];       // clé de signature de la console (DER)
    size_t key_len;
    bool has_template;
    uint8_t header[RENPY_HEADER_LEN];  // en-tête d'un fichier existant, modèle pour un fichier neuf
} RenpyContext;

// Lit tokens/security_keys.txt tel qu'il est dans la save Switch (avec son en-tête)
bool renpy_load_keys(RenpyContext *ctx, const uint8_t *file, size_t len);

// Fichier Switch (avec en-tête) ?
bool renpy_is_switch(const uint8_t *data, size_t len);

// PC -> Switch. `existing` : fichier Switch remplacé (son identifiant est conservé), ou NULL.
// `now` : date d'écriture (secondes Unix). *out alloué (à libérer).
bool renpy_to_switch(const RenpyContext *ctx, const uint8_t *pc, size_t len, const uint8_t *existing,
                     size_t existing_len, uint64_t now, uint8_t **out, size_t *out_len);

// Switch -> PC. false si la save contient un objet non convertible (rien ne doit être envoyé).
// *out alloué (à libérer).
bool renpy_to_pc(const uint8_t *sw, size_t len, uint8_t **out, size_t *out_len);

// Même contenu de jeu (signatures et en-tête mis à part) ?
bool renpy_same_content(const uint8_t *sw, size_t sw_len, const uint8_t *pc, size_t pc_len);

// Date de modification inscrite dans l'en-tête Switch (0 si absente)
uint64_t renpy_switch_mtime(const uint8_t *sw, size_t len);
