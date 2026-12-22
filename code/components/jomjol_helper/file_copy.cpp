// File copy / replace / rename, see file_copy.h and Helper.h.
// No ESP-IDF dependencies: also built by the host tests (test/host).
#include "file_copy.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

#include "wlan_secret_path.h" // isWlanSecretFile(): the WiFi / HTTP passwords

#ifdef ESP_PLATFORM
#include <esp_log.h>
#else // host tests
#define ESP_LOGE(tag, fmt, ...) fprintf(stderr, "E %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) fprintf(stderr, "W %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) fprintf(stderr, "I %s: " fmt "\n", tag, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) ((void)0)
#endif

using std::string;

std::string FormatFileName(std::string input); // Helper.cpp (the host tests: identity)

static const char *TAG = "HELPER";

// The write / close functions CopyFile() uses for its target: fwrite() / fclose(), or a host test's
// (file_copy_set_write_fn_for_test / file_copy_set_close_fn_for_test, host builds only)
static file_write_fn copy_write_fn = fwrite;
static file_close_fn copy_close_fn = fclose;

#ifndef ESP_PLATFORM
void file_copy_set_write_fn_for_test(file_write_fn fn)
{
	copy_write_fn = (fn != NULL) ? fn : fwrite;
}

void file_copy_set_close_fn_for_test(file_close_fn fn)
{
	copy_close_fn = (fn != NULL) ? fn : fclose;
}
#endif

// errno of a failed step, never 0 (a step that failed without setting errno: EIO)
static int failed_errno(int e)
{
	return (e != 0) ? e : EIO;
}

// CopyFile() with the reason of a failure in *error (0 on success, else an errno value, ENOSPC if the target file
// system ran out of room)
static bool copy_file(string input, string output, int *error)
{
	*error = 0;
	input = FormatFileName(input);
	output = FormatFileName(output);

	if (isWlanSecretFile(input.c_str()) || isWlanSecretFile(output.c_str()))
	{
		ESP_LOGW(TAG, "CopyFile: wlan.ini must not be copied");
		*error = EPERM;
		return false;
	}

	FILE *fpSourceFile = fopen(input.c_str(), "rb");

	// Sourcefile existiert nicht sonst gibt es einen Fehler beim Kopierversuch!
	if (!fpSourceFile)
	{
		*error = failed_errno(errno);
		ESP_LOGD(TAG, "File %s existiert nicht!", input.c_str());
		return false;
	}

	errno = 0;
	FILE *fpTargetFile = fopen(output.c_str(), "wb");
	if (!fpTargetFile)
	{
		*error = failed_errno(errno); // ENOSPC: no room for the new file
		ESP_LOGE(TAG, "CopyFile: cannot create %s: %s", output.c_str(), strerror(*error));
		fclose(fpSourceFile);
		return false;
	}

	// Copy in chunks; a failed write (e.g. a full settings partition) removes the partial copy.
	const size_t chunk = 1024;
	char *buf = (char *)malloc(chunk);
	bool ok = (buf != NULL);
	if (!ok)
	{
		*error = ENOMEM;
	}

	while (ok)
	{
		size_t n = fread(buf, 1, chunk, fpSourceFile);
		if (n > 0)
		{
			errno = 0;
			if (copy_write_fn(buf, 1, n, fpTargetFile) != n)
			{
				*error = failed_errno(errno); // ENOSPC: the target file system is full
				ok = false;
				break;
			}
		}
		if (n < chunk)
		{
			if (ferror(fpSourceFile))
			{
				*error = EIO;
				ok = false;
			}
			break;
		}
	}
	free(buf);

	// Close The Files. No fsync() needed: FatFS f_close() and LittleFS lfs_file_close() write the file out (sync), and
	// the fclose() error of the target is checked below (the last buffered data is written there: ENOSPC too).
	fclose(fpSourceFile);
	errno = 0;
	if (copy_close_fn(fpTargetFile) != 0 && ok)
	{
		*error = failed_errno(errno);
		ok = false;
	}

	if (!ok)
	{
		ESP_LOGE(TAG, "CopyFile: copying %s to %s failed: %s", input.c_str(), output.c_str(), strerror(*error));
		unlink(output.c_str());
		return false;
	}

	ESP_LOGD(TAG, "File copied: %s to %s", input.c_str(), output.c_str());

	return true;
}

bool CopyFile(string input, string output)
{
	int error;
	return copy_file(input, output, &error);
}

/* Copy input over output without ever losing output (e.g. a reference image in the settings partition): CopyFile()
 * opens its target with "wb", which truncates it, and removes the partial copy when a write fails, so a failed
 * copy straight over output would delete it. Here the copy goes to "<output>.tmp" on the same file system and is
 * renamed over output only once complete. LittleFS (settings partition) replaces output atomically; FatFS (card)
 * refuses an existing target (EEXIST), so a regular output is removed there first (a short window without it, on
 * the card only). The copy needs room for both files (output and "<output>.tmp") until the rename.
 * False if any step fails; output is then unchanged, except when the FatFS rename fails after output was removed
 * (the complete copy is then left in "<output>.tmp"). wlan.ini (any variant), a directory output and an input that is
 * "<output>.tmp" itself (it would be removed as a leftover) are refused.
 * error (may be NULL): 0 on success, else the errno of the failed step; ENOSPC means the copy did not fit (no room
 * for "<output>.tmp" next to output), EPERM a refused input / output. */
bool CopyFileReplaceWith(string input, string output, file_rename_fn rename_fn, int *error)
{
	int dummy;
	if (error == NULL)
	{
		error = &dummy;
	}
	*error = 0;
	input = FormatFileName(input);
	output = FormatFileName(output);

	if (isWlanSecretFile(input.c_str()) || isWlanSecretFile(output.c_str()))
	{
		ESP_LOGW(TAG, "CopyFileReplace: wlan.ini must not be copied");
		*error = EPERM;
		return false;
	}

	const string tmp = output + ".tmp";
	// Would unlink the source as a "leftover" below. Any case: FatFS (card) names are case-insensitive, so there
	// "X.JPG.TMP" is the same file as "x.jpg.tmp" (on LittleFS this also refuses a distinct name, harmlessly)
	if (strcasecmp(input.c_str(), tmp.c_str()) == 0)
	{
		ESP_LOGE(TAG, "CopyFileReplace: source %s is the temporary copy of %s, refused", input.c_str(), output.c_str());
		*error = EPERM;
		return false;
	}
	unlink(tmp.c_str()); // leftover of an interrupted earlier copy
	if (!copy_file(input, tmp, error)) // removes its partial copy itself
	{
		return false;
	}

	if (rename_fn(tmp.c_str(), output.c_str()) == 0)
	{
		return true;
	}

	int err = errno;
	struct stat st;
	if ((err == EEXIST) && (stat(output.c_str(), &st) == 0) && S_ISREG(st.st_mode) && (unlink(output.c_str()) == 0))
	{
		if (rename_fn(tmp.c_str(), output.c_str()) == 0)
		{
			return true;
		}
		// output is gone now: keep the complete copy in <output>.tmp rather than lose both
		*error = failed_errno(errno);
		ESP_LOGE(TAG, "CopyFileReplace: %s -> %s failed after removing the target: %s, copy kept in %s", tmp.c_str(),
				 output.c_str(), strerror(errno), tmp.c_str());
		return false;
	}
	*error = failed_errno(err);
	ESP_LOGE(TAG, "CopyFileReplace: %s -> %s failed: %s, target kept", tmp.c_str(), output.c_str(), strerror(err));
	unlink(tmp.c_str());
	return false;
}

bool CopyFileReplace(string input, string output)
{
	return CopyFileReplaceWith(input, output, rename, NULL);
}

bool CopyFileReplace(string input, string output, int *error)
{
	return CopyFileReplaceWith(input, output, rename, error);
}

bool RenameFileWith(string from, string to, file_rename_fn rename_fn)
{
	FILE *fpSourceFile = fopen(from.c_str(), "rb");

	// Sourcefile does not exist otherwise there is a mistake when renaming!
	if (!fpSourceFile)
	{
		ESP_LOGE(TAG, "RenameFile: File %s does not exist!", from.c_str());
		return false;
	}

	fclose(fpSourceFile);

	if (rename_fn(from.c_str(), to.c_str()) == 0)
	{
		return true;
	}

	// rename() cannot cross VFS mount points (e.g. the card and the /sdcard/config settings partition in flash): it
	// fails with EXDEV. Copy over the target with CopyFileReplace() (the target is replaced only once the copy is
	// complete, and kept if it fails), and remove the source only after that succeeded: a failure at any step keeps
	// the source, so the two files are never both lost.
	if (errno == EXDEV)
	{
		ESP_LOGI(TAG, "RenameFile: %s -> %s crosses file systems, copying", from.c_str(), to.c_str());
		if (!CopyFileReplaceWith(from, to, rename_fn, NULL))
		{
			ESP_LOGE(TAG, "RenameFile: copying %s over %s failed, source kept", from.c_str(), to.c_str());
			return false;
		}
		if (unlink(from.c_str()) != 0)
		{
			ESP_LOGW(TAG, "RenameFile: %s copied to %s, but removing the source failed: %s", from.c_str(), to.c_str(),
					 strerror(errno));
		}
		return true;
	}

	ESP_LOGE(TAG, "RenameFile: %s -> %s failed: %s", from.c_str(), to.c_str(), strerror(errno));
	return false;
}

bool RenameFile(string from, string to)
{
	return RenameFileWith(from, to, rename);
}

bool isLeftoverJpgTmpName(const char *name)
{
	static const char suffix[] = ".jpg.tmp";
	const size_t n = sizeof(suffix) - 1;
	if (name == NULL || strchr(name, '/') != NULL || isWlanSecretFile(name))
	{
		return false;
	}
	const size_t len = strlen(name);
	return (len > n) && (strcasecmp(name + len - n, suffix) == 0);
}

int RemoveLeftoverJpgTmpFiles(const std::string &dir)
{
	DIR *d = opendir(dir.c_str());
	if (d == NULL)
	{
		return -1;
	}
	// Collect first, remove after closedir(): no unlink while the folder is being read
	std::vector<std::string> names;
	struct dirent *entry;
	while ((entry = readdir(d)) != NULL)
	{
		if (isLeftoverJpgTmpName(entry->d_name))
		{
			names.push_back(entry->d_name);
		}
	}
	closedir(d);

	int removed = 0;
	for (const std::string &name : names)
	{
		const std::string path = dir + "/" + name;
		struct stat st;
		if (stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && unlink(path.c_str()) == 0)
		{
			removed++;
		}
		else
		{
			ESP_LOGW(TAG, "Leftover %s not removed", path.c_str());
		}
	}
	return removed;
}
