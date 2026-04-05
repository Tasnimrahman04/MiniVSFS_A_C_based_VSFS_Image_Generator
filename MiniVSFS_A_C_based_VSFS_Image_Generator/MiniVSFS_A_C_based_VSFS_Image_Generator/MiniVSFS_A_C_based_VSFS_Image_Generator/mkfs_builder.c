#define _FILE_OFFSET_BITS 64
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <time.h>
#include <stdbool.h>
#include <sys/stat.h>

#define BS            4096u
#define INODE_SIZE    128u
#define ROOT_INO      1u

#define MIN_SIZE_KIB    180u
#define MAX_SIZE_KIB   4096u
#define MIN_INODES      128u
#define MAX_INODES      512u

static inline uint64_t ceil_div_u64(uint64_t x, uint64_t y) { return (x + y - 1) / y; }
static inline long block_off(uint64_t blk) { return (long)(blk * (uint64_t)BS); }
static inline void* xcalloc(size_t n, size_t sz){
  void* p = calloc(n, sz);
  if (!p){ fprintf(stderr,"ERROR: out of memory\n"); exit(EXIT_FAILURE); }
  return p;
}
static inline void set_bit(uint8_t* bm, uint64_t idx){ bm[idx>>3] |= (uint8_t)(1u << (idx & 7)); }
static inline int is_little_endian_host(void){
  union { uint16_t u; uint8_t b[2]; } v = { .u = 0x0102 };
  return v.b[0] == 0x02;
}

#pragma pack(push,1)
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
  uint8_t  type;
  char     name[58];
  uint8_t  checksum;
} dirent64_t;
#pragma pack(pop)
_Static_assert(sizeof(dirent64_t)==64, "dirent size mismatch");

static uint32_t CRC32_TAB[256];
static void crc32_init(void){
  for(int i=0;i<256;i++){
    uint32_t c=(uint32_t)i;
    for(int j=0;j<8;j++) c = (c&1)?(0xEDB88320u^(c>>1)):(c>>1);
    CRC32_TAB[i]=c;
  }
}
static uint32_t crc32(const void* data, size_t n){
  const uint8_t* p=(const uint8_t*)data; uint32_t c=0xFFFFFFFFu;
  for(size_t i=0;i<n;i++) c = CRC32_TAB[(c^p[i])&0xFF] ^ (c>>8);
  return c ^ 0xFFFFFFFFu;
}
static uint32_t superblock_crc_finalize(superblock_t *sb){
  sb->checksum = 0;
  uint32_t s = crc32((void*)sb, BS - 4);
  sb->checksum = s;
  return s;
}
static void inode_crc_finalize(inode_t* ino){
  uint8_t tmp[INODE_SIZE]; memcpy(tmp, ino, INODE_SIZE);
  memset(&tmp[120], 0, 8);
  uint32_t c = crc32(tmp, 120);
  ino->inode_crc = (uint64_t)c;
}
static void dirent_checksum_finalize(dirent64_t* de){
  const uint8_t* p=(const uint8_t*)de; uint8_t x=0;
  for(int i=0;i<63;i++) x ^= p[i];
  de->checksum = x;
}

static int write_block(FILE* f, uint64_t blk, const void* buf){
  if (fseek(f, block_off(blk), SEEK_SET)!=0) { perror("seek"); return -1; }
  size_t n = fwrite(buf, 1, BS, f);
  if (n != BS) { perror("write"); return -1; }
  return 0;
}
static int zero_image(FILE* f, uint64_t total_blocks){
  uint8_t* Z = (uint8_t*)xcalloc(1, BS);
  memset(Z, 0, BS);
  for(uint64_t b=0;b<total_blocks;b++){
    if (write_block(f, b, Z) != 0){ free(Z); return -1; }
  }
  free(Z);
  return 0;
}

static void print_bitmap_bits(const uint8_t* bm, size_t nbits, const char* title){
  printf("%s (first %zu bits): ", title, nbits);
  for (size_t i=0;i<nbits;i++){
    int bit = (bm[i>>3] >> (i & 7)) & 1;
    putchar(bit ? '1' : '0');
    if ((i % 8) == 7) putchar(' ');
  }
  putchar('\n');
}

static void print_inode_summary(const inode_t* ino, uint64_t ino_no){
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

static void print_dir_block_overview(const uint8_t* dirblk, size_t slots_to_show){
  printf("root directory block (first %zu slots):\n", slots_to_show);
  for (size_t s=0; s<slots_to_show; s++){
    const dirent64_t* de = (const dirent64_t*)(dirblk + s*64);
    if (de->inode_no == 0) {
      printf("  slot%-2zu: [free]\n", s);
    } else {
      printf("  slot%-2zu: inode=%u, type=%s, name=\"%.*s\", checksum=0x%02X\n",
             s, de->inode_no,
             (de->type==2?"dir":(de->type==1?"file":"?")),
             58, de->name, de->checksum);
    }
  }
}

typedef struct {
  const char* image_path;
  uint32_t size_kib;
  uint32_t inodes;
} args_t;

static void usage(const char* prog){
  fprintf(stderr,
    "Usage:\n"
    "  %s --image out.img --size-kib <180..4096,multiple of 4> --inodes <128..512>\n",
    prog);
}

static int parse_args(int argc, char** argv, args_t* A){
  A->image_path = NULL; A->size_kib = 0; A->inodes = 0;
  for (int i=1;i<argc;i++){
    if (strcmp(argv[i],"--image")==0  && i+1<argc){ A->image_path = argv[++i]; continue; }
    if (strcmp(argv[i],"--size-kib")==0 && i+1<argc){ A->size_kib  = (uint32_t)strtoul(argv[++i],NULL,10); continue; }
    if (strcmp(argv[i],"--inodes")==0 && i+1<argc){ A->inodes    = (uint32_t)strtoul(argv[++i],NULL,10); continue; }
    if (strncmp(argv[i],"--",2)==0){ fprintf(stderr,"ERROR: unknown flag: %s\n", argv[i]); return -1; }
  }
  if (!A->image_path){ fprintf(stderr,"ERROR: missing --image\n"); return -1; }
  if (A->size_kib < MIN_SIZE_KIB || A->size_kib > MAX_SIZE_KIB || (A->size_kib % 4)!=0){
    fprintf(stderr,"ERROR: --size-kib must be in [%u..%u] and a multiple of 4\n", MIN_SIZE_KIB, MAX_SIZE_KIB);
    return -1;
  }
  if (A->inodes < MIN_INODES || A->inodes > MAX_INODES){
    fprintf(stderr,"ERROR: --inodes must be in [%u..%u]\n", MIN_INODES, MAX_INODES);
    return -1;
  }
  return 0;
}

int main(int argc, char** argv){
  crc32_init();

  if (!is_little_endian_host()){
    fprintf(stderr,"ERROR: host is not little-endian; MiniVSFS on-disk format is little-endian.\n");
    return EXIT_FAILURE;
  }

  args_t A;
  if (parse_args(argc, argv, &A) != 0){ usage(argv[0]); return EXIT_FAILURE; }
  struct stat st;
  if (stat(A.image_path, &st) == 0) {
      fprintf(stderr, "ERROR: image file '%s' already exists. Aborting.\n", A.image_path);
      return EXIT_FAILURE;
  }

  const uint64_t total_blocks = ((uint64_t)A.size_kib * 1024ull) / BS;
  if (total_blocks == 0){ fprintf(stderr,"ERROR: computed total_blocks=0\n"); return EXIT_FAILURE; }

  const uint64_t inode_tbl_bytes  = (uint64_t)A.inodes * INODE_SIZE;
  const uint64_t inode_tbl_blocks = ceil_div_u64(inode_tbl_bytes, BS);
  if (inode_tbl_blocks == 0){ fprintf(stderr,"ERROR: inode_table_blocks=0\n"); return EXIT_FAILURE; }

  const uint64_t inode_bitmap_start  = 1, inode_bitmap_blocks = 1;
  const uint64_t data_bitmap_start   = 2, data_bitmap_blocks  = 1;
  const uint64_t inode_table_start   = 3, inode_table_blocks  = inode_tbl_blocks;

  const uint64_t data_region_start   = inode_table_start + inode_table_blocks;
  if (data_region_start >= total_blocks){
    fprintf(stderr,"ERROR: data_region_start=%" PRIu64 " >= total_blocks=%" PRIu64 "\n",
            data_region_start, total_blocks);
    return EXIT_FAILURE;
  }
  const uint64_t data_region_blocks  = total_blocks - data_region_start;
  if (data_region_blocks == 0){
    fprintf(stderr,"ERROR: no data region available (disk too small)\n");
    return EXIT_FAILURE;
  }

  FILE* f = fopen(A.image_path, "wb+");
  if (!f){ perror("ERROR: cannot create output image"); return EXIT_FAILURE; }
  if (zero_image(f, total_blocks) != 0){ fprintf(stderr,"ERROR: failed to zero image\n"); fclose(f); return EXIT_FAILURE; }

  superblock_t sb; memset(&sb, 0, sizeof(sb));
  sb.magic               = 0x4D565346u;   // "MVFS"
  sb.version             = 1u;
  sb.block_size          = BS;

  sb.total_blocks        = total_blocks;
  sb.inode_count         = (uint64_t)A.inodes;

  sb.inode_bitmap_start  = inode_bitmap_start;
  sb.inode_bitmap_blocks = inode_bitmap_blocks;
  sb.data_bitmap_start   = data_bitmap_start;
  sb.data_bitmap_blocks  = data_bitmap_blocks;

  sb.inode_table_start   = inode_table_start;
  sb.inode_table_blocks  = inode_table_blocks;

  sb.data_region_start   = data_region_start;
  sb.data_region_blocks  = data_region_blocks;

  sb.root_inode          = ROOT_INO;
  sb.mtime_epoch         = (uint64_t)time(NULL);
  sb.flags               = 0;

  (void)superblock_crc_finalize(&sb);

  uint8_t sbblk[BS]; memset(sbblk, 0, BS);
  memcpy(sbblk, &sb, sizeof(sb));
  if (write_block(f, 0, sbblk) != 0){ fprintf(stderr,"ERROR: writing superblock\n"); fclose(f); return EXIT_FAILURE; }

  uint8_t* ibm = (uint8_t*)xcalloc(1, BS);
  uint8_t* dbm = (uint8_t*)xcalloc(1, BS);

  const size_t inode_tbl_sz = (size_t)inode_tbl_bytes;
  uint8_t* inode_tbl = (uint8_t*)xcalloc(1, inode_tbl_sz);

  const uint64_t root_dir_absblk = data_region_start;
  set_bit(dbm, 0);

  inode_t root; memset(&root, 0, sizeof(root));
  root.mode       = 0040000;
  root.links      = 2;
  root.uid        = 0;
  root.gid        = 0;
  root.size_bytes = 2u * 64u;
  uint64_t now    = (uint64_t)time(NULL);
  root.atime      = now; root.mtime = now; root.ctime = now;
  root.direct[0]  = (uint32_t)root_dir_absblk;
  for (int i=1;i<12;i++) root.direct[i] = 0;
  root.proj_id    = 1;
  root.uid16_gid16= 0;
  root.xattr_ptr  = 0;
  inode_crc_finalize(&root);

  memcpy(inode_tbl + 0*INODE_SIZE, &root, sizeof(root));
  set_bit(ibm, 0);

  uint8_t dirblk[BS]; memset(dirblk, 0, BS);
  dirent64_t dot;    memset(&dot, 0, sizeof(dot));
  dirent64_t dotdot; memset(&dotdot, 0, sizeof(dotdot));

  dot.inode_no = ROOT_INO; dot.type = 2;
  strncpy(dot.name, ".", sizeof(dot.name)-1);
  dirent_checksum_finalize(&dot);
  memcpy(dirblk + 0*64, &dot, sizeof(dot));

  dotdot.inode_no = ROOT_INO; dotdot.type = 2;
  strncpy(dotdot.name, "..", sizeof(dotdot.name)-1);
  dirent_checksum_finalize(&dotdot);
  memcpy(dirblk + 1*64, &dotdot, sizeof(dotdot));

  if (write_block(f, sb.inode_bitmap_start, ibm) != 0){ fprintf(stderr,"ERROR: writing inode bitmap\n"); goto fail; }
  if (write_block(f, sb.data_bitmap_start,  dbm) != 0){ fprintf(stderr,"ERROR: writing data bitmap\n");  goto fail; }

  for (uint64_t bi=0; bi<sb.inode_table_blocks; ++bi){
    uint8_t out[BS]; memset(out, 0, BS);
    size_t off = (size_t)bi * BS;
    size_t tocopy = BS;
    if (off + tocopy > inode_tbl_sz) tocopy = inode_tbl_sz - off;
    if (tocopy > 0) memcpy(out, inode_tbl + off, tocopy);
    if (write_block(f, sb.inode_table_start + bi, out) != 0){
      fprintf(stderr,"ERROR: writing inode table block %" PRIu64 "\n", bi); goto fail;
    }
  }

  if (write_block(f, root_dir_absblk, dirblk) != 0){
    fprintf(stderr,"ERROR: writing root directory block\n"); goto fail;
  }

  printf("OK: created MiniVSFS image '%s' (%u KiB, %u inodes)\n"
         "    layout: SB=0, IBM=%" PRIu64 ", DBM=%" PRIu64 ", ITBL=%" PRIu64 "..%" PRIu64 ", DATA start=%" PRIu64 " (%" PRIu64 " blocks)\n",
         A.image_path, A.size_kib, A.inodes,
         sb.inode_bitmap_start, sb.data_bitmap_start,
         sb.inode_table_start, sb.inode_table_start + sb.inode_table_blocks - 1,
         sb.data_region_start, sb.data_region_blocks);

  printf("\n=== MiniVSFS Detailed Report ===\n");
  printf("Block size: %u bytes\n", BS);
  printf("Total blocks: %" PRIu64 "\n", sb.total_blocks);
  printf("Superblock: magic=0x%08X, version=%u, checksum=0x%08X\n",
         sb.magic, sb.version, sb.checksum);
  printf("Counts: inode_count=%" PRIu64 "\n", sb.inode_count);
  printf("Regions:\n");
  printf("  inode_bitmap : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb.inode_bitmap_start, sb.inode_bitmap_blocks);
  printf("  data_bitmap  : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb.data_bitmap_start,  sb.data_bitmap_blocks);
  printf("  inode_table  : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb.inode_table_start, sb.inode_table_blocks);
  printf("  data_region  : start=%" PRIu64 " blocks=%" PRIu64 "\n", sb.data_region_start, sb.data_region_blocks);
  printf("Root inode #: %" PRIu64 " (links=2 for '.' and '..')\n", sb.root_inode);

  print_bitmap_bits(ibm, 16, "Inode bitmap");
  print_bitmap_bits(dbm, 16, "Data bitmap");

  const inode_t* ino1 = (const inode_t*)(inode_tbl + 0*INODE_SIZE);
  print_inode_summary(ino1, 1);

  print_dir_block_overview(dirblk, 8);
  printf("Links note: root has links=2 because both '.' and '..' entries point to it.\n\n");

  free(ibm); free(dbm); free(inode_tbl);
  if (fclose(f)!=0){ perror("close"); return EXIT_FAILURE; }
  return EXIT_SUCCESS;

fail:
  free(ibm); free(dbm); free(inode_tbl);
  fclose(f);
  return EXIT_FAILURE;
}


