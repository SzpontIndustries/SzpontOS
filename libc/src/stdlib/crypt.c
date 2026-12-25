/* SzpontOS password records: PHC Argon2id, version 19. */
#include <argon2.h>
#include <limits.h>
#include <blake2/blake2.h>
#include <crypt.h>
#include <string.h>
#include <sys/random.h>

int blake2b256(void *digest, const void *data, size_t size) {
    return blake2b(digest, 32, data, size, NULL, 0);
}

/* Bound resource use before passing an on-disk record to the decoder. */
int crypt_validhash(const char *encoded) {
    static const char prefix[] = "$argon2id$v=19$m=19456,t=2,p=1$";
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (!encoded || strncmp(encoded, prefix, sizeof(prefix) - 1)) return 0;
    const char *salt = encoded + sizeof(prefix) - 1;
    return strlen(salt) == 66 && strspn(salt, alphabet) == 22 && salt[22] == '$' &&
           strspn(salt + 23, alphabet) == 43 && strchr("AQgw", salt[21]) &&
           strchr("AEIMQUYcgkosw048", salt[65]);
}

int crypt_checkpass(const char *key, const char *encoded) {
    if (!key || !*key || !crypt_validhash(encoded)) return -1;
    return argon2id_verify(encoded, key, strlen(key)) == ARGON2_OK ? 0 : -1;
}

int crypt_newhash(const char *key, char *out, size_t size) {
    unsigned char salt[16];
    if (!key || !*key || !out || getentropy(salt, sizeof(salt))) return -1;
    if (argon2id_hash_encoded(2, 19456, 1, key, strlen(key), salt, sizeof(salt),
                              32, out, size) != ARGON2_OK) return -1;
    return crypt_checkpass(key, out);
}

/* Compatibility for consumers passing the complete shadow record as salt. */
char *crypt(const char *key, const char *salt) {
    static char result[128];
    if (crypt_checkpass(key, salt)) return NULL;
    memmove(result, salt, strlen(salt) + 1);
    return result;
}
