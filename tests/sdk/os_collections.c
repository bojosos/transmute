#include <os/assumes.h>
#include <os/collections.h>
#include <os/stdlib.h>
#include <os/string.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

_Static_assert(sizeof(os_map_config_t) == 16 && offsetof(os_set_config_t, initial_size) == 8, "LP64 config ABI");
_Static_assert(sizeof(os_map_128_key_t) == 16 && sizeof(os_map_str_t) == 24 && sizeof(os_set_64_ptr_t) == 24,
               "LP64 collections ABI");

static int maps(void) {
    os_map_config_t config = {.name = "pages", .initial_size = 8};
    os_map_32_t pages;
    int values[32];
    os_map_init(&pages, &config);
    for (uint32_t i = 0; i < 32; ++i) os_map_insert(&pages, i, &values[i]);
    for (uint32_t i = 0; i < 32; i += 2)
        if (os_map_delete(&pages, i) != &values[i] || os_map_find(&pages, i)) return 1;
    if (os_map_count(&pages) != 16 || os_map_find(&pages, 31) != &values[31]) return 2;
    os_map_clear(&pages, NULL);
    if (os_map_count(&pages) || os_map_delete(&pages, 31)) return 3;
    os_map_destroy(&pages);

    os_map_64_t offsets;
    const uint64_t far = UINT64_C(0x100000007);
    os_map_init(&offsets, NULL);
    os_map_insert(&offsets, 7, &values[0]);
    os_map_insert(&offsets, far, &values[1]);
    if (os_map_find(&offsets, 7) != &values[0] || os_map_delete(&offsets, far) != &values[1]) return 4;
    os_map_destroy(&offsets);

    os_map_128_t pairs;
    os_map_128_t *view = &pairs;
    os_map_128_key_t a = {{far, 1}}, b = {{far, 2}}, absent = {{7, 2}};
    os_map_init(view, NULL);
    os_map_insert(view, a, &values[0]);
    os_map_insert(view, b, &values[1]);
    if (os_map_find(view, a) != &values[0] || os_map_find(view, b) != &values[1] || os_map_find(view, absent)) return 5;
    unsigned visits = 0, *seen = &visits;
    os_map_foreach(view, ^bool(os_map_128_key_t key, void *value) {
        if (value && key.x[0] == far && os_map_find(view, key) == value) ++*seen;
        return false;
    });
    if (visits != 1 || os_map_count(view) != 2) return 6;
    // Clear must visit both pairs in either order even if the block returns false.
    int *first = values;
    unsigned cleared = 0, *mask = &cleared;
    os_map_clear(view, ^bool(os_map_128_key_t key, void *value) {
        if (key.x[0] == far && key.x[1] == 1 && value == first) *mask |= 1;
        if (key.x[0] == far && key.x[1] == 2 && value == first + 1) *mask |= 2;
        return false;
    });
    if (cleared != 3 || os_map_count(view)) return 7;
    os_map_destroy(view);
    return 0;
}

static int sets_and_strings(void) {
    uint32_t zero = 0;
    os_set_32_ptr_t zeros;
    os_set_config_t config = {.name = "zero"};
    os_set_init(&zeros, &config);
    os_set_insert(&zeros, &zero);
    if (os_set_find(&zeros, 0) != &zero || os_set_delete(&zeros, 1)) return 8;
    os_set_clear(&zeros, NULL);
    if (os_set_count(&zeros)) return 9;
    os_set_destroy(&zeros);

    uint64_t ids[] = {7, UINT64_C(0x100000007)};
    os_set_64_ptr_t members;
    os_set_64_ptr_t *view = &members;
    os_set_init(view, NULL);
    os_set_insert(view, &ids[0]);
    os_set_insert(view, &ids[1]);
    unsigned visits = 0, *seen = &visits;
    os_set_foreach(view, ^bool(uint64_t *id) {
        if (os_set_find(view, *id) == id) ++*seen;
        return true;
    });
    if (visits != 2 || os_set_delete(view, 7) != &ids[0] || os_set_find(view, ids[1]) != &ids[1]) return 10;
    os_set_destroy(view);

    char stored[] = "section", probe[] = "section";
    os_map_str_t labels;
    os_map_init(&labels, NULL);
    os_map_insert(&labels, stored, &zero);
    if (os_map_entry(&labels, probe) != stored || os_map_find(&labels, probe) != &zero ||
        os_map_delete(&labels, probe) != &zero || os_map_entry(&labels, probe)) return 11;
    os_map_destroy(&labels);
    const char *label = stored;
    const char **slot = &label;
    os_set_str_ptr_t strings;
    os_set_init(&strings, NULL);
    os_set_insert(&strings, slot);
    if (os_set_find(&strings, probe) != slot) return 12;
    visits = 0;
    os_set_clear(&strings, ^bool(const char **item) {
        if (item == slot) ++*seen;
        return true;
    });
    if (visits != 1 || os_set_find(&strings, probe)) return 13;
    os_set_destroy(&strings);
    return 0;
}

static const char *observed;
static void observe_message(const char *text) {
    observed = text;
    os_set_crash_callback(NULL);
}
os_crash_redirect(observe_message)

static int os_helpers(void) {
    const char key[] = "xAlchemy-Darwin";
    const char *text = key + 1;
    if (os_simple_hash_string(text) != UINT64_C(0xc116582223bd10ff) ||
        os_simple_hash(text, 14) != os_simple_hash_string(text) ||
        os_simple_hash_string_with_seed(text, 42) != UINT64_C(0x4b4a797e578e1f3c) ||
        os_simple_hash_with_seed("Alchemy\0Darwin", 14, 42) != UINT64_C(0xa1c99b4e069959ad)) return 14;
    if (strcmp(strerror_np(EPERM), strerror(EPERM)) || strcmp(strerror_np(999), "[invalid]")) return 15;
    if (os_get_crash_callback() != observe_message) return 16;
    _os_crash(text);
    _os_crash("ignored");
    if (observed != text || os_get_crash_callback() != NULL) return 17;
    return 0;
}

int main(void) {
    int status = maps();
    if (!status) status = sets_and_strings();
    if (!status) status = os_helpers();
    if (status) return status;
    puts("SDK OS collections passed");
    return 0;
}
