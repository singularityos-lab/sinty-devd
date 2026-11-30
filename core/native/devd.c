/* What the device manager asks the kernel and the hardware database. */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <linux/ethtool.h>
#include <linux/input.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "foundation/library.h"

#define DEVD_TEXT 4096

static int devd_text(const fdn_string *value, char *out, size_t size) {
    if (value->length >= size || memchr(value->data, 0, value->length)) {
        return -1;
    }
    memcpy(out, value->data, value->length);
    out[value->length] = '\0';
    return 0;
}

/* The hardware database: a trie of modalias patterns kept in one file,
 * mapped once for as long as the program runs. */
struct devd_hwdb {
    char path[DEVD_TEXT];
    const unsigned char *data;
    size_t size;
    uint64_t node_size;
    uint64_t child_size;
    uint64_t value_size;
    uint64_t root;
};

static struct devd_hwdb devd_open;

/* A growing text the matches are written to. */
struct devd_out {
    char *data;
    size_t length;
    size_t room;
};

static void devd_put(struct devd_out *out, const char *text, size_t size) {
    if (out->length + size + 1 > out->room) {
        size_t room = out->room == 0 ? 1024 : out->room * 2;
        char *grown;
        while (room < out->length + size + 1) {
            room *= 2;
        }
        grown = fdn_alloc(room);
        if (out->length > 0) {
            memcpy(grown, out->data, out->length);
        }
        if (out->data != NULL) {
            fdn_dealloc(out->data);
        }
        out->data = grown;
        out->room = room;
    }
    memcpy(out->data + out->length, text, size);
    out->length += size;
}

static uint64_t devd_le64(const struct devd_hwdb *db, uint64_t offset) {
    uint64_t value = 0;
    int byte;
    for (byte = 7; byte >= 0; --byte) {
        value = (value << 8) | db->data[offset + (uint64_t)byte];
    }
    return value;
}

static const char *devd_string(const struct devd_hwdb *db, uint64_t offset) {
    if (offset >= db->size ||
        memchr(db->data + offset, 0, db->size - offset) == NULL) {
        return "";
    }
    return (const char *)db->data + offset;
}

static int devd_node(const struct devd_hwdb *db, uint64_t offset) {
    return offset + 24 <= db->size;
}

static uint64_t devd_children(const struct devd_hwdb *db, uint64_t node) {
    return db->data[node + 8];
}

/* Returns the node a letter leads to from a node, or zero. */
static uint64_t devd_child(const struct devd_hwdb *db, uint64_t node,
                           unsigned char letter) {
    const uint64_t count = devd_children(db, node);
    uint64_t index;
    for (index = 0; index < count; ++index) {
        const uint64_t entry = node + db->node_size + index * db->child_size;
        if (entry + 16 > db->size) {
            return 0;
        }
        if (db->data[entry] == letter) {
            const uint64_t target = devd_le64(db, entry + 8);
            return devd_node(db, target) ? target : 0;
        }
    }
    return 0;
}

static void devd_values(const struct devd_hwdb *db, uint64_t node,
                        struct devd_out *out) {
    const uint64_t base =
        node + db->node_size + devd_children(db, node) * db->child_size;
    const uint64_t count = devd_le64(db, node + 16);
    uint64_t index;
    for (index = 0; index < count; ++index) {
        const uint64_t entry = base + index * db->value_size;
        const char *key;
        const char *value;
        if (entry + 16 > db->size) {
            return;
        }
        key = devd_string(db, devd_le64(db, entry));
        value = devd_string(db, devd_le64(db, entry + 8));
        if (key[0] != ' ') {
            continue;
        }
        devd_put(out, key + 1, strlen(key + 1));
        devd_put(out, "=", 1);
        devd_put(out, value, strlen(value));
        devd_put(out, "\n", 1);
    }
}

/* Walks every pattern below a node and adds the values of those that
 * match what is left of the key. */
static void devd_fnmatch(const struct devd_hwdb *db, uint64_t node,
                         size_t skip, const char *before, const char *search,
                         struct devd_out *out) {
    const char *prefix = devd_string(db, devd_le64(db, node));
    const size_t prefix_size = strlen(prefix);
    const size_t before_size = strlen(before);
    const size_t tail = skip < prefix_size ? prefix_size - skip : 0;
    char *pattern = fdn_alloc(before_size + tail + 2);
    const uint64_t count = devd_children(db, node);
    uint64_t index;
    memcpy(pattern, before, before_size);
    if (tail > 0) {
        memcpy(pattern + before_size, prefix + skip, tail);
    }
    pattern[before_size + tail] = '\0';
    for (index = 0; index < count; ++index) {
        const uint64_t entry = node + db->node_size + index * db->child_size;
        uint64_t target;
        if (entry + 16 > db->size) {
            break;
        }
        target = devd_le64(db, entry + 8);
        if (devd_node(db, target)) {
            pattern[before_size + tail] = (char)db->data[entry];
            pattern[before_size + tail + 1] = '\0';
            devd_fnmatch(db, target, 0, pattern, search, out);
            pattern[before_size + tail] = '\0';
        }
    }
    if (devd_le64(db, node + 16) > 0 && fnmatch(pattern, search, 0) == 0) {
        devd_values(db, node, out);
    }
    fdn_dealloc(pattern);
}

static void devd_lookup(const struct devd_hwdb *db, const char *key,
                        struct devd_out *out) {
    const size_t size = strlen(key);
    uint64_t node = db->root;
    size_t at = 0;
    while (node != 0 && devd_node(db, node)) {
        const uint64_t prefix_offset = devd_le64(db, node);
        static const unsigned char wild[3] = {'*', '?', '['};
        int which;
        if (prefix_offset != 0) {
            const char *prefix = devd_string(db, prefix_offset);
            const size_t prefix_size = strlen(prefix);
            size_t index;
            for (index = 0; index < prefix_size; ++index) {
                const char letter = prefix[index];
                if (letter == '*' || letter == '?' || letter == '[') {
                    devd_fnmatch(db, node, index, "",
                                 at + index < size ? key + at + index : "",
                                 out);
                    return;
                }
                if (at + index >= size || letter != key[at + index]) {
                    return;
                }
            }
            at += prefix_size;
        }
        for (which = 0; which < 3; ++which) {
            const uint64_t child = devd_child(db, node, wild[which]);
            if (child != 0) {
                const char before[2] = {(char)wild[which], '\0'};
                devd_fnmatch(db, child, 0, before, at < size ? key + at : "",
                             out);
            }
        }
        if (at >= size) {
            devd_values(db, node, out);
            return;
        }
        node = devd_child(db, node, (unsigned char)key[at]);
        at += 1;
    }
}

static int devd_map(const char *path) {
    struct stat status;
    void *mapped;
    int file;
    if (devd_open.data != NULL && strcmp(devd_open.path, path) == 0) {
        return 0;
    }
    file = open(path, O_RDONLY | O_CLOEXEC);
    if (file < 0) {
        return errno;
    }
    if (fstat(file, &status) != 0 || status.st_size < 80) {
        close(file);
        return EINVAL;
    }
    mapped = mmap(NULL, (size_t)status.st_size, PROT_READ, MAP_PRIVATE, file, 0);
    close(file);
    if (mapped == MAP_FAILED) {
        return errno;
    }
    if (devd_open.data != NULL) {
        munmap((void *)devd_open.data, devd_open.size);
        devd_open.data = NULL;
    }
    if (memcmp(mapped, "KSLPHHRH", 8) != 0) {
        munmap(mapped, (size_t)status.st_size);
        return EINVAL;
    }
    devd_open.data = mapped;
    devd_open.size = (size_t)status.st_size;
    devd_open.node_size = devd_le64(&devd_open, 32);
    devd_open.child_size = devd_le64(&devd_open, 40);
    devd_open.value_size = devd_le64(&devd_open, 48);
    devd_open.root = devd_le64(&devd_open, 56);
    if (devd_open.node_size < 24 || devd_open.child_size < 16 ||
        devd_open.value_size < 16 || devd_open.root >= devd_open.size) {
        munmap(mapped, devd_open.size);
        devd_open.data = NULL;
        return EINVAL;
    }
    strcpy(devd_open.path, path);
    return 0;
}

/* Looks a key up in a hardware database and returns what it says about
 * it as NAME=value lines; later lines win over earlier ones. */
fdn_string devd_hwdb_lookup(const fdn_string *path, const fdn_string *key,
                            int32_t *code) {
    char file[DEVD_TEXT];
    char wanted[DEVD_TEXT];
    struct devd_out out = {NULL, 0, 0};
    fdn_string result = fdn_string_static("", 0);
    *code = 0;
    if (devd_text(path, file, sizeof(file)) != 0 ||
        devd_text(key, wanted, sizeof(wanted)) != 0) {
        *code = EINVAL;
        return result;
    }
    *code = devd_map(file);
    if (*code != 0) {
        return result;
    }
    devd_lookup(&devd_open, wanted, &out);
    if (out.length == 0) {
        if (out.data != NULL) {
            fdn_dealloc(out.data);
        }
        return result;
    }
    out.data[out.length] = '\0';
    {
        size_t index;
        for (index = 0; index < out.length; ++index) {
            if ((unsigned char)out.data[index] >= 0x80) {
                out.data[index] = '?';
            }
        }
    }
    result.data = out.data;
    result.length = out.length;
    result.owned = 1;
    return result;
}

/* Tells how wide an axis of an input device is, in millimetres; -1
 * when the device does not say. */
int32_t devd_axis_size(const fdn_string *node, uint32_t axis) {
    char path[DEVD_TEXT];
    struct input_absinfo info;
    int file;
    int32_t size = -1;
    if (devd_text(node, path, sizeof(path)) != 0) {
        return -1;
    }
    file = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (file < 0) {
        return -1;
    }
    memset(&info, 0, sizeof(info));
    if (ioctl(file, EVIOCGABS(axis), &info) == 0 && info.resolution > 0 &&
        info.maximum > info.minimum) {
        size = (info.maximum - info.minimum) / info.resolution;
    }
    close(file);
    return size;
}

/* Gives keys of an input device other meanings and changes the ranges of
 * its axes. `keys` holds "scancode code" lines; `axes` holds "axis min max
 * resolution fuzz flat" lines where `-` leaves a value as it is. The scan
 * code that could not be remapped comes back in `failed`. */
int32_t devd_keyboard(const fdn_string *node, const fdn_string *keys,
                      const fdn_string *axes, uint32_t *failed) {
    char path[DEVD_TEXT];
    char *lines;
    char *line;
    char *state = NULL;
    int file;
    int code = 0;
    *failed = 0;
    if (devd_text(node, path, sizeof(path)) != 0) {
        return EINVAL;
    }
    file = open(path, O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (file < 0) {
        return errno;
    }
    lines = fdn_alloc(keys->length + 1);
    memcpy(lines, keys->data, keys->length);
    lines[keys->length] = '\0';
    for (line = strtok_r(lines, "\n", &state); line != NULL && code == 0;
         line = strtok_r(NULL, "\n", &state)) {
        unsigned int pair[2];
        char *end = NULL;
        pair[0] = (unsigned int)strtoul(line, &end, 10);
        pair[1] = (unsigned int)strtoul(end, NULL, 10);
        if (ioctl(file, EVIOCSKEYCODE, pair) != 0) {
            code = errno;
            *failed = pair[0];
        }
    }
    fdn_dealloc(lines);
    lines = fdn_alloc(axes->length + 1);
    memcpy(lines, axes->data, axes->length);
    lines[axes->length] = '\0';
    state = NULL;
    for (line = strtok_r(lines, "\n", &state); line != NULL && code == 0;
         line = strtok_r(NULL, "\n", &state)) {
        struct input_absinfo info;
        char *field = NULL;
        char *word = strtok_r(line, " ", &field);
        const unsigned int axis =
            word != NULL ? (unsigned int)strtoul(word, NULL, 10) : 0;
        int32_t *targets[5];
        int index;
        memset(&info, 0, sizeof(info));
        if (word == NULL || ioctl(file, EVIOCGABS(axis), &info) != 0) {
            continue;
        }
        targets[0] = &info.minimum;
        targets[1] = &info.maximum;
        targets[2] = &info.resolution;
        targets[3] = &info.fuzz;
        targets[4] = &info.flat;
        for (index = 0; index < 5; ++index) {
            word = strtok_r(NULL, " ", &field);
            if (word == NULL) {
                break;
            }
            if (strcmp(word, "-") != 0) {
                *targets[index] = (int32_t)strtol(word, NULL, 10);
            }
        }
        (void)ioctl(file, EVIOCSABS(axis), &info);
    }
    fdn_dealloc(lines);
    close(file);
    return code;
}

/* Returns the address a network card was made with, as twelve hex
 * digits with colons, or the empty text when it has none. */
fdn_string devd_permanent_address(const fdn_string *name) {
    union {
        struct ethtool_perm_addr header;
        unsigned char room[sizeof(struct ethtool_perm_addr) + 32];
    } wanted;
    const unsigned char *address;
    struct ifreq request;
    static const char digits[] = "0123456789abcdef";
    fdn_string result = fdn_string_static("", 0);
    char *text;
    int handle;
    int zero = 1;
    int index;
    if (name->length == 0 || name->length >= IFNAMSIZ) {
        return result;
    }
    memset(&wanted, 0, sizeof(wanted));
    memset(&request, 0, sizeof(request));
    wanted.header.cmd = ETHTOOL_GPERMADDR;
    wanted.header.size = 32;
    memcpy(request.ifr_name, name->data, name->length);
    request.ifr_data = (void *)&wanted;
    handle = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (handle < 0) {
        return result;
    }
    if (ioctl(handle, SIOCETHTOOL, &request) != 0 || wanted.header.size != 6) {
        close(handle);
        return result;
    }
    close(handle);
    address = wanted.room + sizeof(struct ethtool_perm_addr);
    for (index = 0; index < 6; ++index) {
        if (address[index] != 0) {
            zero = 0;
        }
    }
    if (zero) {
        return result;
    }
    text = fdn_alloc(18);
    for (index = 0; index < 6; ++index) {
        text[index * 3] = digits[address[index] >> 4];
        text[index * 3 + 1] = digits[address[index] & 15];
        text[index * 3 + 2] = ':';
    }
    text[17] = '\0';
    result.data = text;
    result.length = 17;
    result.owned = 1;
    return result;
}

/* Asks btrfs whether every device of the file system a node belongs to
 * is there: 1 ready, 0 not yet, -1 when btrfs cannot be asked. */
int32_t devd_btrfs_ready(const fdn_string *node) {
    static char arguments[4096];
    int control;
    int answer;
    if (node->length >= sizeof(arguments) - 9) {
        return -1;
    }
    control = open("/dev/btrfs-control", O_RDWR | O_CLOEXEC);
    if (control < 0) {
        return -1;
    }
    memset(arguments, 0, sizeof(arguments));
    memcpy(arguments + 8, node->data, node->length);
    answer = ioctl(control, 0x90009427UL, arguments);
    close(control);
    if (answer < 0) {
        return -1;
    }
    return answer == 0 ? 1 : 0;
}
