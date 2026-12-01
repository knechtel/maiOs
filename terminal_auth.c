#include "terminal_auth.h"

#include "bearssl.h"
#include "ext4.h"

#define PASSWORD_ROUNDS 600000u
#define CREDENTIAL_FILE ".maios-login"
#define CREDENTIAL_TEMP ".maios-login.tmp"

typedef struct {
    unsigned char version[8];
    unsigned char salt[16];
    unsigned char verifier[32];
    char user[TERMINAL_USER_CAPACITY];
} terminal_credentials_t;

static const unsigned char credential_version[8] = {'M', 'A', 'I', 'O', 'S', 'P', 'W', 2};
static terminal_credentials_t credentials;

void terminal_auth_clear(void *buffer, size_t length)
{
    volatile unsigned char *bytes = buffer;
    while (length--) *bytes++ = 0;
}

static unsigned int byte_difference(const void *left, const void *right, size_t length)
{
    const unsigned char *a = left, *b = right;
    unsigned int difference = 0;
    for (size_t i = 0; i < length; ++i) difference |= a[i] ^ b[i];
    return difference;
}

static void password_verifier(const char *password, size_t length, unsigned char output[32])
{
    br_hmac_key_context key;
    br_hmac_context hmac;
    unsigned char block[32];
    const unsigned char index[] = {0, 0, 0, 1};

    /* PBKDF2-HMAC-SHA256, one 32-byte output block. */
    br_hmac_key_init(&key, &br_sha256_vtable, password, length);
    br_hmac_init(&hmac, &key, sizeof(block));
    br_hmac_update(&hmac, credentials.salt, sizeof(credentials.salt));
    br_hmac_update(&hmac, index, sizeof(index));
    br_hmac_out(&hmac, block);
    for (size_t i = 0; i < sizeof(block); ++i) output[i] = block[i];
    for (unsigned int round = 1; round < PASSWORD_ROUNDS; ++round) {
        br_hmac_init(&hmac, &key, sizeof(block));
        br_hmac_update(&hmac, block, sizeof(block));
        br_hmac_out(&hmac, block);
        for (size_t i = 0; i < sizeof(block); ++i) output[i] ^= block[i];
    }
    terminal_auth_clear(block, sizeof(block));
    terminal_auth_clear(&hmac, sizeof(hmac));
    terminal_auth_clear(&key, sizeof(key));
}

int terminal_auth_valid_user(const char *user)
{
    size_t i = 0;
    for (; i < TERMINAL_USER_CAPACITY && user[i]; ++i) {
        unsigned char c = (unsigned char)user[i];
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') &&
            !(c >= '0' && c <= '9') && c != '_' && c != '-') return 0;
    }
    return i > 0 && i < TERMINAL_USER_CAPACITY;
}

int terminal_auth_create(const char *user, const char *password, size_t length)
{
    if (!terminal_auth_valid_user(user) || length < TERMINAL_PASSWORD_MIN ||
        length >= TERMINAL_PASSWORD_CAPACITY || ext4_entry_type(CREDENTIAL_FILE)) return 0;
    br_prng_seeder seed = br_prng_seeder_system(0);
    if (!seed) return 0;
    br_hmac_drbg_context random;
    br_hmac_drbg_init(&random, &br_sha256_vtable, 0, 0);
    int seeded = seed(&random.vtable);
    if (seeded) br_hmac_drbg_generate(&random, credentials.salt, sizeof(credentials.salt));
    terminal_auth_clear(&random, sizeof(random));
    if (!seeded) return 0;

    terminal_auth_clear(credentials.user, sizeof(credentials.user));
    for (size_t i = 0; user[i]; ++i) credentials.user[i] = user[i];
    for (size_t i = 0; i < sizeof(credential_version); ++i)
        credentials.version[i] = credential_version[i];
    password_verifier(password, length, credentials.verifier);

    if (ext4_entry_type(CREDENTIAL_TEMP) && !ext4_unlink(CREDENTIAL_TEMP)) return 0;
    return ext4_write_private(CREDENTIAL_TEMP, (const uint8_t *)&credentials, sizeof(credentials)) &&
           ext4_rename(CREDENTIAL_TEMP, CREDENTIAL_FILE);
}

int terminal_auth_prepare(void)
{
    if (!ext4_chdir("/")) return -1;
    int type = ext4_entry_type(CREDENTIAL_FILE);
    if (!type) return 0;
    if (type != 1) return -1;

    uint32_t size;
    unsigned char block[1024];
    if (!ext4_read_start(CREDENTIAL_FILE, &size)) return -1;
    size_t legacy_size = offsetof(terminal_credentials_t, user);
    int valid = (size == legacy_size || size == sizeof(credentials)) && ext4_read_block(0, block);
    ext4_read_end();
    if (!valid || byte_difference(block, credential_version, sizeof(credential_version) - 1))
        return -1;
    unsigned int expected_version = size == legacy_size ? 1 : 2;
    if (block[7] != expected_version) return -1;
    unsigned char *destination = (unsigned char *)&credentials;
    for (size_t i = 0; i < size; ++i) destination[i] = block[i];
    if (expected_version == 1) {
        /* The v1 disk format implicitly identifies the existing root account. */
        const char legacy_user[] = "root";
        for (size_t i = 0; i < sizeof(legacy_user); ++i) credentials.user[i] = legacy_user[i];
    }
    return terminal_auth_valid_user(credentials.user) ? 1 : -1;
}

const char *terminal_auth_user(void)
{
    return credentials.user;
}

int terminal_auth_verify(const char *user, const char *password, size_t length)
{
    unsigned char candidate[sizeof(credentials.verifier)];
    password_verifier(password, length, candidate);
    unsigned int difference = byte_difference(candidate, credentials.verifier, sizeof(candidate));
    terminal_auth_clear(candidate, sizeof(candidate));
    size_t i = 0;
    while (user[i] && user[i] == credentials.user[i]) ++i;
    return difference == 0 && user[i] == credentials.user[i];
}
