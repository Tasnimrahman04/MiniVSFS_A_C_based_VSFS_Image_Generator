#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <getopt.h>
#include <sys/stat.h>
#include <time.h>
#include <inttypes.h>

#define BS 4096u
#define INODE_SIZE 128u
#define ROOT_INO 1u
#define DIRECT_MAX 12
#define MAX_NAME_LEN 58
#define INODES_PER_BLOCK (BS / INODE_SIZE)
#define MAX_FILES_IN_ROOT (BS / 64)

#pragma pack(push, 1)
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t block_size;
    uint64_t total_blocks;
    uint64_t inode_count;
    uint64_t inode_bitmap_start;
    uint64_t inode_bitmap_blocks;
    uint64_t data_bitmap_start;
    uint64_t data_bitmap_blocks;
    uint64_t inode_table_start;
    uint64_t inode_table_blocks;
    uint64_t data_region_start;
    uint64_t data_region_blocks;
    uint64_t root_inode;
    uint64_t mtime_epoch;
    uint64_t flags;
    uint32_t checksum;
} superblock_t;
#pragma pack(pop)
_Static_assert(sizeof(superblock_t) <= BS, "superblock must fit one block");

#pragma pack(push,1)
typedef struct {
    uint16_t mode;
    uint16_t links;
    uint32_t uid;
    uint32_t gid;
    uint64_t size_bytes;
    uint64_t atime, mtime, ctime;
    uint32_t direct[12];
    uint32_t reserved_0, reserved_1, reserved_2;
    uint32_t proj_id;
    uint32_t uid16_gid16;
    uint64_t xattr_ptr;
    uint64_t inode_crc;
} inode_t;
#pragma pack(pop)
_Static_assert(sizeof(inode_t)==INODE_SIZE, "inode size mismatch");

#pragma pack(push,1)
typedef struct {
    uint32_t inode_no;
    uint8_t type;
    char name[58];
    uint8_t checksum;
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");

uint32_t CRC32_TAB[256];
void crc32_init(void){
    for (uint32_t i=0;i<256;i++){
        uint32_t c=i;
        for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
        CRC32_TAB[i]=c;
    }
}
uint32_t crc32(const void* data, size_t n){
    const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
    for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
    return c ^ 0xFFFFFFFFu;
}

static uint32_t superblock_crc_finalize(superblock_t *sb) {
    sb->checksum = 0;
    uint32_t s = crc32((void *) sb, sizeof(superblock_t) - 4);
    sb->checksum = s;
    return s;
}

void inode_crc_finalize(inode_t* ino){
    uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
    memset(&tmp[120], 0, 8);
    uint32_t c = crc32(tmp, 120);
    ino->inode_crc = (uint64_t)c;
}

void dirent_checksum_finalize(dirent64_t* de) {
    const uint8_t* p = (const uint8_t*)de;
    uint8_t x = 0;
    for (int i = 0; i < 63; i++) x ^= p[i];
    de->checksum = x;
}

static int dirent_name_equals(const char name58[58], const char *base) {
    size_t L = strlen(base);
    if (L > MAX_NAME_LEN) return 0;
    char tmp[58];
    memset(tmp, 0, 58);
    memcpy(tmp, base, L);
    return memcmp(name58, tmp, 58) == 0;
}

int check_duplicates(const uint8_t *dir_data_block, const char *filename) {
    for (size_t i = 0; i < MAX_FILES_IN_ROOT; ++i) {
        dirent64_t *de = (dirent64_t *)(dir_data_block + i * sizeof(dirent64_t));
        if (de->inode_no != 0 && dirent_name_equals(de->name, filename)) {
            return 1;
        }
    }
    return 0;
}

uint32_t find_free_inode(const uint8_t *inode_bitmap) {
    for (size_t i = 2; i < BS * 8; ++i) {
        if (!((inode_bitmap[i / 8] >> (i % 8)) & 1)) {
            return i;
        }
    }
    return 0;
}

uint32_t find_free_data_block(const uint8_t *data_bitmap) {
    for (size_t i = 1; i < BS * 8; ++i) {
        if (!((data_bitmap[i / 8] >> (i % 8)) & 1)) {
            return i;
        }
    }
    return 0;
}

void set_bitmap_bit(uint8_t *bitmap, uint32_t index) {
    bitmap[index / 8] |= (1 << (index % 8));
}

void print_superblock_info(const superblock_t *sb) {
    printf("OK: image '%s' (%u KiB, %u inodes)\n", "test", (unsigned)(sb->total_blocks * BS / 1024), (unsigned)sb->inode_count);
    printf("     layout: SB=0, IBM=%" PRIu64 ", DBM=%" PRIu64 ", ITBL=%" PRIu64 "..%" PRIu64 ", DATA start=%" PRIu64 " (%" PRIu64 " blocks)\n",
           sb->inode_bitmap_start, sb->data_bitmap_start,
           sb->inode_table_start, sb->inode_table_start + sb->inode_table_blocks - 1,
           sb->data_region_start, sb->data_region_blocks);
    printf("\n=== MiniVSFS Detailed Report ===\n");
    printf("Block size: %u bytes\n", BS);
    printf("Total blocks: %" PRIu64 "\n", sb->total_blocks);
    printf("Superblock: magic=0x%08X, version=%u, checksum=0x%08X\n",
           sb->magic, sb->version, sb->checksum);
    printf("Counts: inode_count=%" PRIu64 "\n", sb->inode_count);
    printf("Regions:\n");
    printf("  inode_bitmap : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb->inode_bitmap_start, sb->inode_bitmap_blocks);
    printf("  data_bitmap  : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb->data_bitmap_start, sb->data_bitmap_blocks);
    printf("  inode_table  : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb->inode_table_start, sb->inode_table_blocks);
    printf("  data_region  : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb->data_region_start, sb->data_region_blocks);
    printf("Root inode #: %" PRIu64 " (links=2 for '.' and '..')\n", sb->root_inode);
}

void print_inode_summary(const inode_t* ino, uint64_t ino_no) {
    printf("inode #%" PRIu64 ":\n", ino_no);
    printf("  mode: %s (octal %06o)\n",
           (ino->mode==0040000) ? "DIR":"FILE", ino->mode);
    printf("  links: %u\n", (unsigned)ino->links);
    printf("  size_bytes: %" PRIu64 "\n", ino->size_bytes);
    printf("  atime/mtime/ctime (epoch): %" PRIu64 "/%" PRIu64 "/%" PRIu64 "\n",
           ino->atime, ino->mtime, ino->ctime);
    printf("  direct[0..11] (absolute blocks):");
    for(int i=0;i<12;i++) printf(" %u", ino->direct[i]);
    printf("\n  proj_id: %u, xattr_ptr: %" PRIu64 "\n", ino->proj_id, ino->xattr_ptr);
    printf("  inode_crc (low32): 0x%08x\n", (unsigned)(ino->inode_crc & 0xffffffffu));
}

void print_root_directory_details(const uint8_t *dir_data_block) {
    printf("root directory block (first 8 slots):\n");
    for (size_t i = 0; i < 8; ++i) {
        dirent64_t *de = (dirent64_t *)(dir_data_block + i * sizeof(dirent64_t));
        if (de->inode_no == 0) {
            printf("  slot%-2zu: [free]\n", i);
        } else {
            char type_str[10];
            if (de->type == 2) strcpy(type_str, "dir");
            else if (de->type == 1) strcpy(type_str, "file");
            else strcpy(type_str, "?");
            printf("  slot%-2zu: inode=%u, type=%s, name=\"%s\", checksum=0x%02X\n",
                   i, de->inode_no, type_str, de->name, de->checksum);
        }
    }
}

void print_bitmaps_preview(const uint8_t *inode_bitmap, const uint8_t *data_bitmap) {
    printf("Inode bitmap (first 16 bits): ");
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 8; ++j) {
            int bit = (inode_bitmap[i] >> j) & 1;
            putchar(bit ? '1' : '0');
        }
        printf(" ");
    }
    printf("\nData bitmap (first 16 bits): ");
    for (int i = 0; i < 2; ++i) {
        for (int j = 0; j < 8; ++j) {
            int bit = (data_bitmap[i] >> j) & 1;
            putchar(bit ? '1' : '0');
        }
        printf(" ");
    }
    printf("\n");
}

int main(int argc, char *argv[]) {
    crc32_init();

    char *input_image = NULL;
    char *output_image = NULL;
    char **files = NULL;
    int num_files = 0;

    static struct option long_options[] = {
        {"input", required_argument, 0, 'i'},
        {"output", required_argument, 0, 'o'},
        {"file", required_argument, 0, 'f'},
        {0, 0, 0, 0}
    };

    int opt;
    while ((opt = getopt_long(argc, argv, "i:o:f:", long_options, NULL)) != -1) {
        switch (opt) {
            case 'i':
                input_image = optarg;
                break;
            case 'o':
                output_image = optarg;
                break;
            case 'f':
                goto end_opt_loop;
            case '?':
                fprintf(stderr, "Usage: %s --input <input_image> --output <output_image> --file <file1> [file2 ...]\n", argv[0]);
                exit(1);
        }
    }
end_opt_loop:;

    files = &argv[optind - 1];
    num_files = argc - (optind - 1);
    
    if (strcmp(files[0], "--file") == 0) {
        files = &argv[optind];
        num_files = argc - optind;
    }

    if (input_image == NULL || output_image == NULL || num_files == 0) {
        fprintf(stderr, "Error: Missing required arguments.\n");
        exit(1);
    }

    struct stat st_in;
    if (stat(input_image, &st_in) != 0) {
        perror("Error: input image not found");
        exit(1);
    }

    printf("Adding files to MiniVSFS image: %s\n", input_image);

    FILE *fi = fopen(input_image, "rb+");
    if (fi == NULL) {
        perror("Error opening input image");
        exit(1);
    }

    superblock_t sb;
    if (fread(&sb, sizeof(sb), 1, fi) != 1) {
        fprintf(stderr, "Error reading superblock\n");
        fclose(fi);
        exit(1);
    }

    uint8_t inode_bitmap[BS];
    fseek(fi, sb.inode_bitmap_start * BS, SEEK_SET);
    if (fread(inode_bitmap, 1, BS, fi) != BS) {
        fprintf(stderr, "Error reading inode bitmap\n");
        fclose(fi);
        exit(1);
    }

    uint8_t data_bitmap[BS];
    fseek(fi, sb.data_bitmap_start * BS, SEEK_SET);
    if (fread(data_bitmap, 1, BS, fi) != BS) {
        fprintf(stderr, "Error reading data bitmap\n");
        fclose(fi);
        exit(1);
    }
    
    if (!((inode_bitmap[0] >> 0) & 1)) {
        set_bitmap_bit(inode_bitmap, 0);
    }
    if (!((inode_bitmap[0] >> 1) & 1)) {
        set_bitmap_bit(inode_bitmap, 1);
    }
    
    fseek(fi, sb.inode_bitmap_start * BS, SEEK_SET);
    fwrite(inode_bitmap, 1, BS, fi);

    inode_t root_inode;
    fseek(fi, sb.inode_table_start * BS + (sb.root_inode - 1) * INODE_SIZE, SEEK_SET);
    if (fread(&root_inode, sizeof(root_inode), 1, fi) != 1) {
        fprintf(stderr, "Error reading root inode\n");
        fclose(fi);
        exit(1);
    }

    uint8_t dirblk[BS];
    fseek(fi, sb.data_region_start * BS + (root_inode.direct[0] - sb.data_region_start) * BS, SEEK_SET);
    if (fread(dirblk, 1, BS, fi) != BS) {
        fprintf(stderr, "Error reading root directory block\n");
        fclose(fi);
        exit(1);
    }

    int files_added_count = 0;
    char **added_files = (char **)calloc(num_files, sizeof(char *));

    for (int i = 0; i < num_files; ++i) {
        struct stat st_file;
        if (stat(files[i], &st_file) != 0) {
            perror("Error getting file stats");
            continue;
        }

        if (check_duplicates(dirblk, files[i])) {
            fprintf(stderr, "Error: Duplicate file '%s' already exists in the image. Skipping.\n", files[i]);
            continue;
        }

        uint32_t free_inode_idx = find_free_inode(inode_bitmap);
        uint32_t free_data_block_idx = find_free_data_block(data_bitmap);

        if (free_inode_idx == 0 || free_data_block_idx == 0) {
            fprintf(stderr, "Error: Not enough free space to add '%s'.\n", files[i]);
            continue;
        }
        
        FILE *in_file = fopen(files[i], "rb");
        if (!in_file) {
            perror("Error opening source file");
            continue;
        }

        uint8_t file_content[BS];
        size_t bytes_read = fread(file_content, 1, BS, in_file);
        fclose(in_file);

        set_bitmap_bit(inode_bitmap, free_inode_idx);
        set_bitmap_bit(data_bitmap, free_data_block_idx);

        inode_t new_inode;
        memset(&new_inode, 0, sizeof(new_inode));
        new_inode.mode = 0100644;
        new_inode.size_bytes = st_file.st_size;
        new_inode.mtime = time(NULL);
        new_inode.atime = new_inode.mtime;
        new_inode.ctime = new_inode.mtime;
        new_inode.links = 1;
        new_inode.direct[0] = sb.data_region_start + free_data_block_idx;
        new_inode.proj_id = 1;
        inode_crc_finalize(&new_inode);

        fseek(fi, sb.inode_table_start * BS + (free_inode_idx - 1) * INODE_SIZE, SEEK_SET);
        fwrite(&new_inode, sizeof(new_inode), 1, fi);
        fseek(fi, sb.data_region_start * BS + free_data_block_idx * BS, SEEK_SET);
        fwrite(file_content, 1, bytes_read, fi);

        int found_dirent = 0;
        int used_slot = -1;
        for (size_t j = 0; j < MAX_FILES_IN_ROOT; ++j) {
            dirent64_t *de = (dirent64_t *)(dirblk + j * sizeof(dirent64_t));
            if (de->inode_no == 0) {
                de->inode_no = free_inode_idx;
                de->type = 1;
                snprintf(de->name, sizeof(de->name), "%s", files[i]);
                dirent_checksum_finalize(de);
                found_dirent = 1;
                used_slot = j;
                break;
            }
        }

        if (!found_dirent) {
            fprintf(stderr, "Error: Root directory is full. Could not add '%s'.\n", files[i]);
            continue;
        }

        root_inode.links++;
        root_inode.size_bytes += sizeof(dirent64_t);
        root_inode.mtime = time(NULL);

        added_files[files_added_count] = files[i];
        files_added_count++;

        printf("\n=== Allocation Results ===\n");
        printf("New inode #: %u\n", free_inode_idx);
        printf("Data blocks (absolute): %u\n", new_inode.direct[0]);
        printf("Directory slot used in '/': %d (0-based)\n", used_slot);
    }

    fseek(fi, sb.inode_bitmap_start * BS, SEEK_SET);
    fwrite(inode_bitmap, 1, BS, fi);
    fseek(fi, sb.data_bitmap_start * BS, SEEK_SET);
    fwrite(data_bitmap, 1, BS, fi);
    fseek(fi, sb.data_region_start * BS + (root_inode.direct[0] - sb.data_region_start) * BS, SEEK_SET);
    fwrite(dirblk, 1, BS, fi);

    inode_crc_finalize(&root_inode);
    fseek(fi, sb.inode_table_start * BS + (sb.root_inode - 1) * INODE_SIZE, SEEK_SET);
    fwrite(&root_inode, sizeof(root_inode), 1, fi);

    sb.mtime_epoch = time(NULL);
    superblock_crc_finalize(&sb);
    fseek(fi, 0, SEEK_SET);
    fwrite(&sb, sizeof(sb), 1, fi);

    fclose(fi);

    FILE *modified_input = fopen(input_image, "rb");
    if (!modified_input) {
        perror("Error re-opening modified input image");
        exit(1);
    }
    FILE *output_file = fopen(output_image, "wb");
    if (!output_file) {
        perror("Error creating output image");
        fclose(modified_input);
        exit(1);
    }

    char buffer[BS];
    size_t n;
    while ((n = fread(buffer, 1, BS, modified_input)) > 0) {
        fwrite(buffer, 1, n, output_file);
    }

    fclose(modified_input);
    fclose(output_file);

    print_superblock_info(&sb);
    printf("\n");
    print_bitmaps_preview(inode_bitmap, data_bitmap);
    
    FILE *re_read_fi = fopen(output_image, "rb");
    fseek(re_read_fi, sb.inode_table_start * BS + (sb.root_inode - 1) * INODE_SIZE, SEEK_SET);
    if (fread(&root_inode, sizeof(root_inode), 1, re_read_fi) != 1) {
        fprintf(stderr, "Error re-reading root inode for final output\n");
    }
    fseek(re_read_fi, sb.data_region_start * BS + (root_inode.direct[0] - sb.data_region_start) * BS, SEEK_SET);
    if (fread(dirblk, 1, BS, re_read_fi) != BS) {
        fprintf(stderr, "Error re-reading directory block for final output\n");
    }
    fclose(re_read_fi);

    print_inode_summary(&root_inode, sb.root_inode);
    print_root_directory_details(dirblk);
    printf("Links note: root has links=%" PRIu16 " because both '.' and '..' entries point to it.\n\n", root_inode.links);

    if (files_added_count > 0) {
        printf("✅ Final image created: %s\n", output_image);
        printf("📂 Files added:\n");
        for (int i = 0; i < files_added_count; ++i) {
            printf("  - %s\n", added_files[i]);
        }
    } else {
        printf("\nNo new files were added.\n");
    }

    free(added_files);

    return 0;
}

