/* Host driver around ESP-IDF's FatFS, used by the tests to open card images the way the
   firmware's FatFS would.

   fatfs_host IMAGE VOL CMD [ARGS]
     VOL: pN = MBR partition N through FatFS's own partition lookup (VolToPart),
          fN = partition N mounted as a "super floppy" at the partition's LBA offset
               (what the firmware's diskio shim does).
     CMD: info                 label, FAT type, cluster size, free clusters
          ls                   recursive listing: "D path" / "F path size sclust frags"
          stat PATH            "F path size sclust frags"
          cat PATH             file contents to stdout
          mkfile PATH NBYTES   create a file through FatFS (pattern data), then read it back
   Exit status 0 on success. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"

static FILE *img;
static DWORD floppy_offset;  /* LBA offset for pdrv 1 */

const PARTITION VolToPart[FF_VOLUMES] = {{0, 1}, {0, 2}, {0, 3}, {1, 0}};

DSTATUS disk_initialize(BYTE pdrv) { (void)pdrv; return 0; }
DSTATUS disk_status(BYTE pdrv) { (void)pdrv; return 0; }

static DWORD base(BYTE pdrv) { return pdrv == 1 ? floppy_offset : 0; }

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count) {
    if (fseeko(img, (off_t)(base(pdrv) + sector) * 512, SEEK_SET)) return RES_ERROR;
    return fread(buff, 512, count, img) == count ? RES_OK : RES_ERROR;
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count) {
    if (fseeko(img, (off_t)(base(pdrv) + sector) * 512, SEEK_SET)) return RES_ERROR;
    return fwrite(buff, 512, count, img) == count ? RES_OK : RES_ERROR;
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff) {
    (void)pdrv;
    if (cmd == CTRL_SYNC) return fflush(img) ? RES_ERROR : RES_OK;
    if (cmd == GET_SECTOR_SIZE) { *(WORD *)buff = 512; return RES_OK; }
    if (cmd == GET_BLOCK_SIZE) { *(DWORD *)buff = 8192; return RES_OK; }
    return RES_PARERR;
}

void *ff_memalloc(UINT msize) { return malloc(msize); }
void ff_memfree(void *mblock) { free(mblock); }

static int fragments(FIL *fp, DWORD *sclust) {
    static DWORD tbl[64];
    *sclust = fp->obj.sclust;
    if (fp->obj.objsize == 0) return 0;
    tbl[0] = 64;
    fp->cltbl = tbl;
    FRESULT r = f_lseek(fp, CREATE_LINKMAP);
    fp->cltbl = NULL;
    if (r == FR_NOT_ENOUGH_CORE) return 99;
    if (r != FR_OK) return -1;
    return (int)(tbl[0] - 2) / 2;   /* table: size, (len, start) pairs, terminator */
}

static int print_file(const char *path) {
    FIL f;
    FRESULT r = f_open(&f, path, FA_READ);
    if (r != FR_OK) { printf("E %s open=%d\n", path, r); return 1; }
    DWORD sc;
    int fr = fragments(&f, &sc);
    printf("F %s %lu %lu %d\n", path, (unsigned long)f_size(&f), (unsigned long)sc, fr);
    f_close(&f);
    return 0;
}

static int walk(char *path, size_t len) {
    FF_DIR d;
    FILINFO fi;
    int bad = 0;
    FRESULT r = f_opendir(&d, path);
    if (r != FR_OK) { printf("E %s opendir=%d\n", path, r); return 1; }
    for (;;) {
        r = f_readdir(&d, &fi);
        if (r != FR_OK) { printf("E %s readdir=%d\n", path, r); bad = 1; break; }
        if (!fi.fname[0]) break;
        size_t n = strlen(fi.fname);
        if (len + 1 + n + 1 >= 1024) { bad = 1; continue; }
        path[len] = '/';
        memcpy(path + len + 1, fi.fname, n + 1);
        if (fi.fattrib & AM_DIR) {
            printf("D %s\n", path);
            bad |= walk(path, len + 1 + n);
        } else {
            bad |= print_file(path);
        }
        path[len] = 0;
    }
    f_closedir(&d);
    return bad;
}

int main(int argc, char **argv) {
    if (argc < 4) { fprintf(stderr, "usage: %s IMAGE VOL CMD [ARGS]\n", argv[0]); return 2; }
    img = fopen(argv[1], "r+b");
    if (!img) { perror(argv[1]); return 2; }
    char kind = argv[2][0];
    int part = atoi(argv[2] + 1);
    if ((kind != 'p' && kind != 'f') || part < 1 || part > 3) return 2;
    char drv[4];
    if (kind == 'p') {
        snprintf(drv, sizeof drv, "%d:", part - 1);
    } else {
        unsigned char mbr[512];
        if (fread(mbr, 1, 512, img) != 512) return 2;
        const unsigned char *e = mbr + 446 + 16 * (part - 1);
        floppy_offset = e[8] | e[9] << 8 | e[10] << 16 | (DWORD)e[11] << 24;
        snprintf(drv, sizeof drv, "3:");
    }
    static FATFS fs;
    FRESULT r = f_mount(&fs, drv, 1);
    if (r != FR_OK) { printf("E mount=%d\n", r); return 1; }
    const char *cmd = argv[3];
    char path[1024];
    if (!strcmp(cmd, "info")) {
        char label[40];
        DWORD vsn, nfree;
        FATFS *pfs;
        f_getlabel(drv, label, &vsn);
        r = f_getfree(drv, &nfree, &pfs);
        if (r != FR_OK) { printf("E getfree=%d\n", r); return 1; }
        printf("label=%s fs_type=%d csize=%u n_fatent=%lu free=%lu\n", label, pfs->fs_type,
               pfs->csize, (unsigned long)pfs->n_fatent, (unsigned long)nfree);
        return 0;
    }
    if (!strcmp(cmd, "ls")) {
        snprintf(path, sizeof path, "%s", drv);
        return walk(path, strlen(path));
    }
    if (argc < 5) return 2;
    snprintf(path, sizeof path, "%s%s", drv, argv[4]);
    if (!strcmp(cmd, "stat")) return print_file(path);
    if (!strcmp(cmd, "cat")) {
        FIL f;
        BYTE buf[4096];
        UINT n;
        if (f_open(&f, path, FA_READ) != FR_OK) return 1;
        while (f_read(&f, buf, sizeof buf, &n) == FR_OK && n) fwrite(buf, 1, n, stdout);
        f_close(&f);
        return 0;
    }
    if (!strcmp(cmd, "mkfile") && argc >= 6) {
        long want = atol(argv[5]);
        FIL f;
        BYTE buf[4096];
        UINT n;
        r = f_open(&f, path, FA_WRITE | FA_CREATE_ALWAYS);
        if (r != FR_OK) { printf("E create=%d\n", r); return 1; }
        for (long i = 0; i < want; i += sizeof buf) {
            UINT chunk = (UINT)((want - i) < (long)sizeof buf ? (want - i) : (long)sizeof buf);
            for (UINT j = 0; j < chunk; j++) buf[j] = (BYTE)((i + j) * 7);
            if (f_write(&f, buf, chunk, &n) != FR_OK || n != chunk) { printf("E write\n"); return 1; }
        }
        f_close(&f);
        if (f_open(&f, path, FA_READ) != FR_OK) return 1;
        long got = 0;
        while (f_read(&f, buf, sizeof buf, &n) == FR_OK && n) {
            for (UINT j = 0; j < n; j++)
                if (buf[j] != (BYTE)((got + j) * 7)) { printf("E readback\n"); return 1; }
            got += n;
        }
        f_close(&f);
        f_unmount(drv);
        printf("OK %ld\n", got);
        return got == want ? 0 : 1;
    }
    return 2;
}
