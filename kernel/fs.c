#include "fs.h"
#include "ata.h"
#include "serial.h"
#include "string.h"

#define FS_SYSTEM_VOLUME 0
#define FS_DISK_MAGIC    "MATENFS1"
#define FS_DISK_VERSION  1u
#define FS_DIR_LBA       1u
#define FS_DATA_LBA      2u
#define FS_SECTORS_PER_FILE 4

static fs_file files[FS_VOLUMES][FS_MAX_FILES];
static int counts[FS_VOLUMES];
static int persistent;
static const char *volume_names[FS_VOLUMES] = {
    "SYSTEM",
    "DISC"
};

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void put_u32(uint8_t *p, uint32_t value)
{
    p[0] = (uint8_t)(value & 0xFF);
    p[1] = (uint8_t)((value >> 8) & 0xFF);
    p[2] = (uint8_t)((value >> 16) & 0xFF);
    p[3] = (uint8_t)((value >> 24) & 0xFF);
}

static void copy_name(char *dst, const char *src)
{
    int i = 0;

    while (src[i] && i < FS_MAX_NAME - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

static fs_file *create_file(int volume, const char *name)
{
    fs_file *file;

    if (volume < 0 || volume >= FS_VOLUMES || counts[volume] >= FS_MAX_FILES)
        return 0;

    file = &files[volume][counts[volume]++];
    memset(file, 0, sizeof(*file));
    copy_name(file->name, name);
    return file;
}

/* On-disk layout of the ATA data disk:
 *   LBA 0: superblock, magic "MATENFS1", version, file count
 *   LBA 1: 12 directory entries, each name[20] + size(u32)
 *   LBA 2 + i*4: four 512-byte data sectors for file i
 * Only the SYSTEM volume is persisted; DISC remains a RAM volume. */

static int fs_sync_system(void)
{
    uint8_t super[512];
    uint8_t directory[512];
    uint8_t sector[512];
    int i;
    int s;

    if (!ata_available())
        return 0;

    memset(super, 0, sizeof(super));
    memcpy(super, FS_DISK_MAGIC, 8);
    put_u32(super + 8, FS_DISK_VERSION);
    put_u32(super + 12, (uint32_t)counts[FS_SYSTEM_VOLUME]);
    if (!ata_write_sector(0, super)) {
        serial_write("fs: write superblock failed\n");
        return 0;
    }

    memset(directory, 0, sizeof(directory));
    for (i = 0; i < counts[FS_SYSTEM_VOLUME] && i < FS_MAX_FILES; i++) {
        fs_file *file = &files[FS_SYSTEM_VOLUME][i];
        int n = 0;

        while (n < FS_MAX_NAME - 1 && file->name[n]) {
            directory[i * 24 + n] = (uint8_t)file->name[n];
            n++;
        }
        put_u32(directory + i * 24 + 20, (uint32_t)file->size);
    }
    if (!ata_write_sector(FS_DIR_LBA, directory)) {
        serial_write("fs: write directory failed\n");
        return 0;
    }

    for (i = 0; i < counts[FS_SYSTEM_VOLUME] && i < FS_MAX_FILES; i++) {
        int size = files[FS_SYSTEM_VOLUME][i].size;

        if (size < 0)
            size = 0;
        if (size > FS_MAX_DATA)
            size = FS_MAX_DATA;
        for (s = 0; s < FS_SECTORS_PER_FILE; s++) {
            int offset = s * 512;
            int chunk = 0;

            memset(sector, 0, sizeof(sector));
            if (offset < size) {
                chunk = size - offset;
                if (chunk > 512)
                    chunk = 512;
                memcpy(sector, files[FS_SYSTEM_VOLUME][i].data + offset, (size_t)chunk);
            }
            if (!ata_write_sector(FS_DATA_LBA + (uint32_t)i * FS_SECTORS_PER_FILE + (uint32_t)s, sector)) {
                serial_write("fs: write file data failed\n");
                return 0;
            }
        }
    }
    if (!ata_flush()) {
        serial_write("fs: FLUSH failed\n");
        return 0;
    }
    serial_write("fs: SYSTEM synced\n");
    return 1;
}

static int fs_format_empty(void)
{
    uint8_t super[512];
    uint8_t directory[512];

    if (!ata_available())
        return 0;
    memset(super, 0, sizeof(super));
    memset(directory, 0, sizeof(directory));
    memcpy(super, FS_DISK_MAGIC, 8);
    put_u32(super + 8, FS_DISK_VERSION);
    put_u32(super + 12, 0);
    if (!ata_write_sector(0, super)) {
        serial_write("fs: write empty superblock failed\n");
        return 0;
    }
    if (!ata_write_sector(FS_DIR_LBA, directory)) {
        serial_write("fs: write empty directory failed\n");
        return 0;
    }
    if (!ata_flush()) {
        serial_write("fs: format FLUSH failed\n");
        return 0;
    }
    return 1;
}

/* Return 1 loaded, 0 invalid magic/version, -1 I/O error. */
static int fs_load_system(void)
{
    uint8_t super[512];
    uint8_t directory[512];
    uint8_t sector[512];
    uint32_t count;
    uint32_t i;

    if (!ata_read_sector(0, super))
        return -1;
    if (strncmp((const char *)super, FS_DISK_MAGIC, 8) != 0)
        return 0;
    if (get_u32(super + 8) != FS_DISK_VERSION)
        return 0;

    count = get_u32(super + 12);
    if (count > FS_MAX_FILES)
        count = FS_MAX_FILES;
    if (!ata_read_sector(FS_DIR_LBA, directory))
        return -1;

    counts[FS_SYSTEM_VOLUME] = 0;
    for (i = 0; i < count; i++) {
        const uint8_t *entry = directory + i * 24;
        char name[FS_MAX_NAME];
        uint32_t size;
        fs_file *file;
        int n;
        int s;

        memset(name, 0, sizeof(name));
        for (n = 0; n < FS_MAX_NAME - 1 && entry[n]; n++)
            name[n] = (char)entry[n];
        if (!name[0])
            continue;

        size = get_u32(entry + 20);
        if (size > FS_MAX_DATA)
            size = FS_MAX_DATA;

        file = create_file(FS_SYSTEM_VOLUME, name);
        if (!file)
            break;
        file->size = (int)size;

        for (s = 0; s < FS_SECTORS_PER_FILE; s++) {
            int offset = s * 512;
            int chunk;

            if (!ata_read_sector(FS_DATA_LBA + (uint32_t)i * FS_SECTORS_PER_FILE + (uint32_t)s, sector))
                return -1;
            if (offset >= (int)size)
                continue;
            chunk = (int)size - offset;
            if (chunk > 512)
                chunk = 512;
            memcpy(file->data + offset, sector, (size_t)chunk);
        }
    }
    return 1;
}

static void add_defaults(void)
{
    fs_file *file;

    file = create_file(0, "readme.txt");
    if (file) {
        const char *text = "matenOS file system\n"
                           "SYSTEM is saved on the ATA data disk.\n"
                           "Open a file and press Save in Notepad.\n"
                           "Use Files to copy it to DISC.\n";
        file->size = (int)strlen(text);
        memcpy(file->data, text, (size_t)file->size);
    }

    file = create_file(0, "notes.txt");
    if (file) {
        const char *text = "todo:\n- try the calculator\n- draw something\n- edit this file\n";
        file->size = (int)strlen(text);
        memcpy(file->data, text, (size_t)file->size);
    }

    file = create_file(1, "manual.txt");
    if (file) {
        const char *text = "This DISC volume lives in RAM.\n"
                           "SYSTEM is saved on the ATA data disk.\n";
        file->size = (int)strlen(text);
        memcpy(file->data, text, (size_t)file->size);
    }
}

static void add_disc_default(void)
{
    fs_file *file;

    file = create_file(1, "manual.txt");
    if (file) {
        const char *text = "This DISC volume lives in RAM.\n"
                           "SYSTEM is saved on the ATA data disk.\n";
        file->size = (int)strlen(text);
        memcpy(file->data, text, (size_t)file->size);
    }
}

void fs_init(void)
{
    int loaded;

    counts[0] = 0;
    counts[1] = 0;
    persistent = 0;

    serial_write("fs: ");
    if (!ata_available()) {
        serial_write("running in RAM only\n");
        add_defaults();
        return;
    }
    serial_write("ATA data disk online\n");

    loaded = fs_load_system();
    if (loaded > 0) {
        persistent = 1;
        add_disc_default();
        serial_write("fs: SYSTEM restored from ATA disk\n");
        return;
    }
    if (loaded < 0) {
        counts[0] = 0;
        counts[1] = 0;
        add_defaults();
        serial_write("fs: SYSTEM read failed, using RAM\n");
        return;
    }

    /* Magic/version mismatch: write a valid empty filesystem first, then
     * install the factory SYSTEM files. */
    if (!fs_format_empty())
        serial_write("fs: format failed\n");
    counts[0] = 0;
    counts[1] = 0;
    add_defaults();
    if (fs_sync_system()) {
        persistent = 1;
        serial_write("fs: SYSTEM created on ATA disk\n");
    } else {
        serial_write("fs: SYSTEM save failed\n");
    }
}

int fs_persistent(void)
{
    return persistent;
}

const char *fs_volume_name(int volume)
{
    if (volume < 0 || volume >= FS_VOLUMES)
        return "?";
    return volume_names[volume];
}

int fs_count(int volume)
{
    if (volume < 0 || volume >= FS_VOLUMES)
        return 0;
    return counts[volume];
}

fs_file *fs_at(int volume, int index)
{
    if (volume < 0 || volume >= FS_VOLUMES || index < 0 || index >= counts[volume])
        return 0;
    return &files[volume][index];
}

fs_file *fs_find(int volume, const char *name)
{
    int i;

    for (i = 0; i < fs_count(volume); i++) {
        if (!strcmp(files[volume][i].name, name))
            return &files[volume][i];
    }
    return 0;
}

fs_file *fs_create(int volume, const char *name)
{
    fs_file *existing = fs_find(volume, name);
    fs_file *file;

    if (existing)
        return existing;
    file = create_file(volume, name);
    if (file && volume == FS_SYSTEM_VOLUME && !fs_sync_system()) {
        serial_write("fs: create sync failed\n");
        return 0;
    }
    return file;
}

int fs_delete(int volume, const char *name)
{
    int i;

    if (volume < 0 || volume >= FS_VOLUMES)
        return 0;

    for (i = 0; i < counts[volume]; i++) {
        if (!strcmp(files[volume][i].name, name)) {
            int j;
            for (j = i; j < counts[volume] - 1; j++)
                files[volume][j] = files[volume][j + 1];
            counts[volume]--;
            if (volume == FS_SYSTEM_VOLUME && !fs_sync_system()) {
                serial_write("fs: delete sync failed\n");
                return 0;
            }
            return 1;
        }
    }
    return 0;
}

int fs_write(int volume, const char *name, const void *data, int size)
{
    fs_file *file = fs_find(volume, name);

    if (!file && volume >= 0 && volume < FS_VOLUMES)
        file = create_file(volume, name);
    if (!file)
        return 0;
    if (size < 0)
        size = 0;
    if (size > FS_MAX_DATA)
        size = FS_MAX_DATA;
    file->size = size;
    memcpy(file->data, data, (size_t)size);
    if (volume == FS_SYSTEM_VOLUME && !fs_sync_system()) {
        serial_write("fs: save sync failed\n");
        return 0;
    }
    return 1;
}

int fs_copy(int from_volume, const char *name, int to_volume)
{
    fs_file *source = fs_find(from_volume, name);
    fs_file *target;

    if (!source || to_volume < 0 || to_volume >= FS_VOLUMES)
        return 0;
    target = fs_create(to_volume, name);
    if (!target)
        return 0;
    target->size = source->size;
    memcpy(target->data, source->data, (size_t)source->size);
    if (to_volume == FS_SYSTEM_VOLUME && !fs_sync_system()) {
        serial_write("fs: copy sync failed\n");
        return 0;
    }
    return 1;
}
