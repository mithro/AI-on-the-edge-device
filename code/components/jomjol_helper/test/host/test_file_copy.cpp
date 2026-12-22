// Host tests of file_copy.cpp: CopyFileReplace() keeps its target when the copy fails, refuses wlan.ini and a
// directory target, falls back to remove + rename where rename() refuses an existing target (FatFS: EEXIST), and
// RenameFile() across file systems (EXDEV) never loses both files, and reports a full target file system as ENOSPC
// (injected write function, or close function: ENOSPC first at fclose()). Runs in a fresh temporary folder.
#include "file_copy.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <string>

std::string FormatFileName(std::string input) // Helper.cpp: identity except on Windows
{
    return input;
}

static int failures = 0;

#define EXPECT(cond)                                                                                                 \
    do                                                                                                               \
    {                                                                                                                \
        if (!(cond))                                                                                                 \
        {                                                                                                            \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                                   \
            failures++;                                                                                              \
        }                                                                                                            \
    } while (0)

static std::string dir;

static std::string P(const char *name)
{
    return dir + "/" + name;
}

static void writeFile(const std::string &path, const std::string &content)
{
    FILE *f = fopen(path.c_str(), "wb");
    if (f == NULL)
    {
        printf("cannot create %s\n", path.c_str());
        exit(2);
    }
    fwrite(content.data(), 1, content.size(), f);
    fclose(f);
}

static bool exists(const std::string &path)
{
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

// Content of a file, or "<missing>"
static std::string readFile(const std::string &path)
{
    FILE *f = fopen(path.c_str(), "rb");
    if (f == NULL)
    {
        return "<missing>";
    }
    std::string s;
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    {
        s.append(buf, n);
    }
    fclose(f);
    return s;
}

// Like FatFS: an existing target is refused with EEXIST
static int renameFat(const char *from, const char *to)
{
    if (exists(to))
    {
        errno = EEXIST;
        return -1;
    }
    return rename(from, to);
}

// Like FatFS, and the second rename (after the target was removed) fails too
static int renameFatThenFail(const char *, const char *to)
{
    if (exists(to))
    {
        errno = EEXIST;
        return -1;
    }
    errno = EIO;
    return -1;
}

// Across VFS mount points: from and to on different file systems (the test folder is one, so the copy path runs)
static int renameXdev(const char *, const char *)
{
    errno = EXDEV;
    return -1;
}

// RenameFile() across mount points: its own rename fails with EXDEV, the renames that follow (CopyFileReplace on the
// target file system) act as renameAfterXdev says
static file_rename_fn renameAfterXdev = rename;
static int renameXdevCalls = 0;
static int renameXdevFirst(const char *from, const char *to)
{
    if (renameXdevCalls++ == 0)
    {
        errno = EXDEV;
        return -1;
    }
    return renameAfterXdev(from, to);
}

static bool renameFileAcross(const std::string &from, const std::string &to, file_rename_fn after)
{
    renameAfterXdev = after;
    renameXdevCalls = 0;
    return RenameFileWith(from, to, renameXdevFirst);
}

static void testReplace(void)
{
    // New target, and an existing one replaced; no .tmp left
    writeFile(P("src.jpg"), "new image");
    EXPECT(CopyFileReplace(P("src.jpg"), P("new.jpg")));
    EXPECT(readFile(P("new.jpg")) == "new image");
    writeFile(P("dst.jpg"), "old image");
    EXPECT(CopyFileReplace(P("src.jpg"), P("dst.jpg")));
    EXPECT(readFile(P("dst.jpg")) == "new image");
    EXPECT(!exists(P("dst.jpg.tmp")));
    EXPECT(readFile(P("src.jpg")) == "new image");

    // A leftover .tmp of an interrupted earlier copy does not get in the way
    writeFile(P("dst.jpg"), "old image");
    writeFile(P("dst.jpg.tmp"), "half");
    EXPECT(CopyFileReplace(P("src.jpg"), P("dst.jpg")));
    EXPECT(readFile(P("dst.jpg")) == "new image");
    EXPECT(!exists(P("dst.jpg.tmp")));

    // Larger than one copy chunk (1024 bytes)
    std::string big(5000, 'x');
    big[4321] = 'y';
    writeFile(P("big.jpg"), big);
    EXPECT(CopyFileReplace(P("big.jpg"), P("dst.jpg")));
    EXPECT(readFile(P("dst.jpg")) == big);
}

static void testFailedCopyKeepsTarget(void)
{
    // Missing source: the target is kept, no .tmp
    writeFile(P("keep.jpg"), "old image");
    EXPECT(!CopyFileReplace(P("missing.jpg"), P("keep.jpg")));
    EXPECT(readFile(P("keep.jpg")) == "old image");
    EXPECT(!exists(P("keep.jpg.tmp")));

    // A source that fails while being read (a directory: fopen works, fread fails): target kept, no .tmp
    mkdir(P("srcdir").c_str(), 0755);
    EXPECT(!CopyFileReplace(P("srcdir"), P("keep.jpg")));
    EXPECT(readFile(P("keep.jpg")) == "old image");
    EXPECT(!exists(P("keep.jpg.tmp")));

    // The .tmp cannot be created (its folder is missing): nothing changes
    EXPECT(!CopyFileReplace(P("src.jpg"), P("nofolder/x.jpg")));
    EXPECT(!exists(P("nofolder")));
}

static void testWlanRefused(void)
{
    writeFile(P("wlan.ini"), "ssid=secret");
    writeFile(P("plain.ini"), "plain");
    const char *names[] = {"wlan.ini", "WLAN.INI", "wlan.ini.tmp", "wlan.ini.bak", "Wlan.Ini.", "WLANIN~1.INI"};
    for (const char *n : names)
    {
        EXPECT(!CopyFileReplace(P("plain.ini"), P(n)));
        EXPECT(!CopyFileReplace(P(n), P("out.ini")));
    }
    EXPECT(readFile(P("wlan.ini")) == "ssid=secret");
    EXPECT(!exists(P("out.ini")));
    EXPECT(!exists(P("wlan.ini.tmp")));
    // CopyFile and RenameFile (across file systems) refuse it too
    EXPECT(!CopyFile(P("wlan.ini"), P("out.ini")));
    EXPECT(!RenameFileWith(P("wlan.ini"), P("out.ini"), renameXdev));
    EXPECT(readFile(P("wlan.ini")) == "ssid=secret");
    EXPECT(!exists(P("out.ini")));
}

static void testDirectoryTargetRefused(void)
{
    // POSIX rename() of a file over a directory fails (EISDIR): refused, the directory and its file kept
    mkdir(P("dirtarget").c_str(), 0755);
    writeFile(P("dirtarget/inside.txt"), "inside");
    EXPECT(!CopyFileReplace(P("src.jpg"), P("dirtarget")));
    EXPECT(readFile(P("dirtarget/inside.txt")) == "inside");
    EXPECT(!exists(P("dirtarget.tmp")));
    // FatFS-like EEXIST: the target is not a regular file, so it is not removed
    EXPECT(!CopyFileReplaceWith(P("src.jpg"), P("dirtarget"), renameFat));
    EXPECT(readFile(P("dirtarget/inside.txt")) == "inside");
    EXPECT(!exists(P("dirtarget.tmp")));
}

static void testSourceIsTmpRefused(void)
{
    // input == output + ".tmp": refused before the leftover removal, so the source is not unlinked
    writeFile(P("self.jpg.tmp"), "source");
    writeFile(P("self.jpg"), "target");
    EXPECT(!CopyFileReplace(P("self.jpg.tmp"), P("self.jpg")));
    EXPECT(readFile(P("self.jpg.tmp")) == "source");
    EXPECT(readFile(P("self.jpg")) == "target");
    EXPECT(!CopyFileReplaceWith(P("self.jpg.tmp"), P("self.jpg"), renameFat));
    EXPECT(readFile(P("self.jpg.tmp")) == "source");
    EXPECT(readFile(P("self.jpg")) == "target");
    // Any case (FatFS names are case-insensitive): "SELF.JPG.TMP" is the temporary copy of "self.jpg" there
    writeFile(P("case.jpg.tmp"), "source");
    writeFile(P("case.jpg"), "target");
    EXPECT(!CopyFileReplace(P("CASE.JPG.TMP"), P("case.jpg")));
    EXPECT(!CopyFileReplace(P("case.jpg.TMP"), P("case.jpg")));
    EXPECT(!CopyFileReplaceWith(P("case.JPG.tmp"), P("case.jpg"), renameFat));
    EXPECT(readFile(P("case.jpg.tmp")) == "source");
    EXPECT(readFile(P("case.jpg")) == "target");
    // RenameFile across file systems goes through the same check: both kept
    EXPECT(!RenameFileWith(P("self.jpg.tmp"), P("self.jpg"), renameXdev));
    EXPECT(readFile(P("self.jpg.tmp")) == "source");
    EXPECT(readFile(P("self.jpg")) == "target");
}

// Injected write function: like a full file system after `enospcAllowBytes` bytes (a short write, errno ENOSPC)
static size_t enospcAllowBytes = 0;
static size_t enospcWritten = 0;
static size_t writeEnospc(const void *buf, size_t size, size_t count, FILE *f)
{
    const size_t want = size * count;
    size_t room = (enospcWritten < enospcAllowBytes) ? (enospcAllowBytes - enospcWritten) : 0;
    size_t n = (want < room) ? want : room;
    if (n > 0)
    {
        n = fwrite(buf, 1, n, f);
        enospcWritten += n;
    }
    if (n < want)
    {
        errno = ENOSPC;
    }
    return (size != 0) ? n / size : 0;
}

// Injected write function: fails without setting errno (reported as EIO)
static size_t writeFailNoErrno(const void *, size_t, size_t, FILE *)
{
    errno = 0;
    return 0;
}

static void testEnospc(void)
{
    // The settings partition has no room for "<out>.tmp": false with ENOSPC, the target kept, no .tmp left
    std::string big(5000, 'n');
    writeFile(P("nospace_src.jpg"), big);
    writeFile(P("nospace.jpg"), "old image");
    int error = 0;

    // Full at once (the first chunk)
    enospcAllowBytes = 0;
    enospcWritten = 0;
    file_copy_set_write_fn_for_test(writeEnospc);
    EXPECT(!CopyFileReplace(P("nospace_src.jpg"), P("nospace.jpg"), &error));
    EXPECT(error == ENOSPC);
    EXPECT(readFile(P("nospace.jpg")) == "old image");
    EXPECT(!exists(P("nospace.jpg.tmp")));

    // Full in the middle of the copy (after two chunks), FatFS-like rename too
    enospcAllowBytes = 2048;
    enospcWritten = 0;
    error = 0;
    EXPECT(!CopyFileReplaceWith(P("nospace_src.jpg"), P("nospace.jpg"), renameFat, &error));
    EXPECT(error == ENOSPC);
    EXPECT(readFile(P("nospace.jpg")) == "old image");
    EXPECT(!exists(P("nospace.jpg.tmp")));

    // A new target: nothing left behind
    enospcAllowBytes = 1000;
    enospcWritten = 0;
    error = 0;
    EXPECT(!CopyFileReplace(P("nospace_src.jpg"), P("nospace_new.jpg"), &error));
    EXPECT(error == ENOSPC);
    EXPECT(!exists(P("nospace_new.jpg")));
    EXPECT(!exists(P("nospace_new.jpg.tmp")));

    // A write that fails without errno: an error, but not ENOSPC (500, not 507)
    file_copy_set_write_fn_for_test(writeFailNoErrno);
    error = 0;
    EXPECT(!CopyFileReplace(P("nospace_src.jpg"), P("nospace.jpg"), &error));
    EXPECT(error == EIO);
    EXPECT(readFile(P("nospace.jpg")) == "old image");
    EXPECT(!exists(P("nospace.jpg.tmp")));

    // Plain CopyFile with a full target removes its partial copy too
    file_copy_set_write_fn_for_test(writeEnospc);
    enospcAllowBytes = 1024;
    enospcWritten = 0;
    EXPECT(!CopyFile(P("nospace_src.jpg"), P("nospace_plain.jpg")));
    EXPECT(!exists(P("nospace_plain.jpg")));

    // Room enough (the limit above the file size): works, error 0
    enospcAllowBytes = 100000;
    enospcWritten = 0;
    error = 123;
    EXPECT(CopyFileReplace(P("nospace_src.jpg"), P("nospace.jpg"), &error));
    EXPECT(error == 0);
    EXPECT(readFile(P("nospace.jpg")) == big);
    file_copy_set_write_fn_for_test(NULL); // fwrite again

    // Other failures are not ENOSPC: missing source (ENOENT), refused wlan.ini / source == .tmp (EPERM)
    error = 0;
    EXPECT(!CopyFileReplace(P("nospace_missing.jpg"), P("nospace.jpg"), &error));
    EXPECT(error == ENOENT);
    writeFile(P("wlan_src.ini"), "x");
    error = 0;
    EXPECT(!CopyFileReplace(P("wlan_src.ini"), P("wlan.ini"), &error));
    EXPECT(error == EPERM);
    writeFile(P("nospace.jpg.tmp"), "source");
    error = 0;
    EXPECT(!CopyFileReplace(P("nospace.jpg.tmp"), P("nospace.jpg"), &error));
    EXPECT(error == EPERM);
    EXPECT(readFile(P("nospace.jpg.tmp")) == "source");
    unlink(P("nospace.jpg.tmp").c_str());
    // The rename fails (not EEXIST): its errno, target kept
    error = 0;
    EXPECT(!CopyFileReplaceWith(P("nospace_src.jpg"), P("nospace.jpg"), renameXdev, &error));
    EXPECT(error == EXDEV);
    EXPECT(readFile(P("nospace.jpg")) == big);
}

// Injected close function: closes the file (no leak), then fails like a file system that found no room for the last
// buffered data at the close (every write itself succeeded)
static int closeCalls = 0;
static int closeEnospc(FILE *f)
{
    closeCalls++;
    fclose(f);
    errno = ENOSPC;
    return EOF;
}

// Injected close function: closes the file, then fails without setting errno (reported as EIO)
static int closeFailNoErrno(FILE *f)
{
    fclose(f);
    errno = 0;
    return EOF;
}

static void testEnospcAtClose(void)
{
    // ENOSPC first appears at fclose() (the writes all succeeded): false with ENOSPC (507 for the settings
    // partition), the target kept, the partial "<out>.tmp" removed
    std::string big(3000, 'c');
    writeFile(P("closefail_src.jpg"), big);
    writeFile(P("closefail.jpg"), "old image");
    int error = 0;

    file_copy_set_close_fn_for_test(closeEnospc);
    closeCalls = 0;
    EXPECT(!CopyFileReplace(P("closefail_src.jpg"), P("closefail.jpg"), &error));
    EXPECT(error == ENOSPC);
    EXPECT(closeCalls == 1); // only the target goes through the hook (the source is closed with fclose())
    EXPECT(readFile(P("closefail.jpg")) == "old image");
    EXPECT(!exists(P("closefail.jpg.tmp")));

    // FatFS-like rename: the same, the target kept
    error = 0;
    EXPECT(!CopyFileReplaceWith(P("closefail_src.jpg"), P("closefail.jpg"), renameFat, &error));
    EXPECT(error == ENOSPC);
    EXPECT(readFile(P("closefail.jpg")) == "old image");
    EXPECT(!exists(P("closefail.jpg.tmp")));

    // A new target: nothing left behind; plain CopyFile() removes its copy too
    error = 0;
    EXPECT(!CopyFileReplace(P("closefail_src.jpg"), P("closefail_new.jpg"), &error));
    EXPECT(error == ENOSPC);
    EXPECT(!exists(P("closefail_new.jpg")));
    EXPECT(!exists(P("closefail_new.jpg.tmp")));
    EXPECT(!CopyFile(P("closefail_src.jpg"), P("closefail_plain.jpg")));
    EXPECT(!exists(P("closefail_plain.jpg")));

    // A close that fails without errno: an error, but not ENOSPC (500, not 507)
    file_copy_set_close_fn_for_test(closeFailNoErrno);
    error = 0;
    EXPECT(!CopyFileReplace(P("closefail_src.jpg"), P("closefail.jpg"), &error));
    EXPECT(error == EIO);
    EXPECT(readFile(P("closefail.jpg")) == "old image");
    EXPECT(!exists(P("closefail.jpg.tmp")));

    // fclose() again: works
    file_copy_set_close_fn_for_test(NULL);
    error = 123;
    EXPECT(CopyFileReplace(P("closefail_src.jpg"), P("closefail.jpg"), &error));
    EXPECT(error == 0);
    EXPECT(readFile(P("closefail.jpg")) == big);
}

static void testFatFallback(void)
{
    // FatFS refuses an existing target: removed, then renamed
    writeFile(P("fat.jpg"), "old image");
    EXPECT(CopyFileReplaceWith(P("src.jpg"), P("fat.jpg"), renameFat));
    EXPECT(readFile(P("fat.jpg")) == "new image");
    EXPECT(!exists(P("fat.jpg.tmp")));
    // New target: the first rename works
    EXPECT(CopyFileReplaceWith(P("src.jpg"), P("fatnew.jpg"), renameFat));
    EXPECT(readFile(P("fatnew.jpg")) == "new image");

    // The rename after the removal fails: false, the complete copy kept in .tmp (never both lost)
    writeFile(P("fat2.jpg"), "old image");
    EXPECT(!CopyFileReplaceWith(P("src.jpg"), P("fat2.jpg"), renameFatThenFail));
    EXPECT(!exists(P("fat2.jpg")));
    EXPECT(readFile(P("fat2.jpg.tmp")) == "new image");

    // Another error than EEXIST: the target is kept, the .tmp removed
    writeFile(P("fat3.jpg"), "old image");
    EXPECT(!CopyFileReplaceWith(P("src.jpg"), P("fat3.jpg"), renameXdev));
    EXPECT(readFile(P("fat3.jpg")) == "old image");
    EXPECT(!exists(P("fat3.jpg.tmp")));
}

static void testRenameFile(void)
{
    // Same file system
    writeFile(P("r1"), "one");
    EXPECT(RenameFile(P("r1"), P("r2")));
    EXPECT(!exists(P("r1")));
    EXPECT(readFile(P("r2")) == "one");
    // Missing source
    EXPECT(!RenameFile(P("nothere"), P("r3")));

    // Across file systems (EXDEV): copied over the target, then the source removed
    writeFile(P("x1"), "moved");
    writeFile(P("x2"), "old");
    EXPECT(renameFileAcross(P("x1"), P("x2"), rename));
    EXPECT(!exists(P("x1")));
    EXPECT(readFile(P("x2")) == "moved");
    EXPECT(!exists(P("x2.tmp")));

    // Across file systems, and the copy cannot be put in place (its rename fails, not EEXIST): source and target
    // both kept
    writeFile(P("y1"), "source");
    writeFile(P("y2"), "target");
    EXPECT(!renameFileAcross(P("y1"), P("y2"), renameXdev));
    EXPECT(readFile(P("y1")) == "source");
    EXPECT(readFile(P("y2")) == "target");
    EXPECT(!exists(P("y2.tmp")));

    // Across file systems onto a FatFS-like target whose final rename fails: the source is kept, so the moved
    // content is never lost (the target's complete copy is in .tmp)
    writeFile(P("z1"), "source");
    writeFile(P("z2"), "target");
    EXPECT(!renameFileAcross(P("z1"), P("z2"), renameFatThenFail));
    EXPECT(readFile(P("z1")) == "source");
    EXPECT(readFile(P("z2.tmp")) == "source");
}

static void testLeftoverSweep(void)
{
    EXPECT(isLeftoverJpgTmpName("ref0.jpg.tmp"));
    EXPECT(isLeftoverJpgTmpName("ref0_org.jpg.tmp"));
    EXPECT(isLeftoverJpgTmpName("REFERENCE.JPG.TMP"));
    EXPECT(!isLeftoverJpgTmpName(".jpg.tmp"));
    EXPECT(!isLeftoverJpgTmpName("ref0.jpg"));
    EXPECT(!isLeftoverJpgTmpName("config.ini.tmp"));
    EXPECT(!isLeftoverJpgTmpName("model.tflite.tmp"));
    EXPECT(!isLeftoverJpgTmpName("ref0.jpg.tmp.x"));
    EXPECT(!isLeftoverJpgTmpName("wlan.ini.tmp"));
    EXPECT(!isLeftoverJpgTmpName("wlan.ini.jpg.tmp"));
    EXPECT(!isLeftoverJpgTmpName("WLAN.INI.JPG.TMP"));
    EXPECT(!isLeftoverJpgTmpName("a/b.jpg.tmp"));
    EXPECT(!isLeftoverJpgTmpName(""));
    EXPECT(!isLeftoverJpgTmpName(NULL));

    const std::string sweep = P("sweep");
    mkdir(sweep.c_str(), 0755);
    writeFile(sweep + "/ref0.jpg.tmp", "half");
    writeFile(sweep + "/ref1_org.JPG.TMP", "half");
    writeFile(sweep + "/ref0.jpg", "image");
    writeFile(sweep + "/config.ini", "[x]");
    writeFile(sweep + "/config.ini.tmp", "seed");
    writeFile(sweep + "/wlan.ini.tmp", "ssid=secret");
    writeFile(sweep + "/wlan.ini.jpg.tmp", "ssid=secret");
    mkdir((sweep + "/dir.jpg.tmp").c_str(), 0755);
    mkdir((sweep + "/sub").c_str(), 0755);
    writeFile(sweep + "/sub/deep.jpg.tmp", "half");

    EXPECT(RemoveLeftoverJpgTmpFiles(sweep) == 2);
    EXPECT(!exists(sweep + "/ref0.jpg.tmp"));
    EXPECT(!exists(sweep + "/ref1_org.JPG.TMP"));
    EXPECT(readFile(sweep + "/ref0.jpg") == "image");
    EXPECT(exists(sweep + "/config.ini"));
    EXPECT(exists(sweep + "/config.ini.tmp"));
    EXPECT(readFile(sweep + "/wlan.ini.tmp") == "ssid=secret");
    EXPECT(exists(sweep + "/wlan.ini.jpg.tmp"));
    EXPECT(exists(sweep + "/dir.jpg.tmp"));
    EXPECT(exists(sweep + "/sub/deep.jpg.tmp"));
    EXPECT(RemoveLeftoverJpgTmpFiles(sweep) == 0);
    EXPECT(RemoveLeftoverJpgTmpFiles(P("nosuchdir")) == -1);
}

int main(void)
{
    char tmpl[] = "/tmp/test_file_copy.XXXXXX";
    if (mkdtemp(tmpl) == NULL)
    {
        printf("mkdtemp failed\n");
        return 2;
    }
    dir = tmpl;

    testReplace();
    testFailedCopyKeepsTarget();
    testWlanRefused();
    testDirectoryTargetRefused();
    testSourceIsTmpRefused();
    testEnospc();
    testEnospcAtClose();
    testFatFallback();
    testRenameFile();
    testLeftoverSweep();

    std::string cmd = "rm -rf '" + dir + "'";
    if (system(cmd.c_str()) != 0)
    {
        printf("cleanup of %s failed\n", dir.c_str());
    }

    if (failures != 0)
    {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("All file_copy tests passed\n");
    return 0;
}
