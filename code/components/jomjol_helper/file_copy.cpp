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

bool CopyFile(string input, string output)
{
	input = FormatFileName(input);
	output = FormatFileName(output);

	if (isWlanSecretFile(input.c_str()) || isWlanSecretFile(output.c_str()))
	{
		ESP_LOGW(TAG, "CopyFile: wlan.ini must not be copied");
		return false;
	}

	FILE *fpSourceFile = fopen(input.c_str(), "rb");

	// Sourcefile existiert nicht sonst gibt es einen Fehler beim Kopierversuch!
	if (!fpSourceFile)
	{
		ESP_LOGD(TAG, "File %s existiert nicht!", input.c_str());
		return false;
	}

	FILE *fpTargetFile = fopen(output.c_str(), "wb");
	if (!fpTargetFile)
	{
		ESP_LOGE(TAG, "CopyFile: cannot create %s", output.c_str());
		fclose(fpSourceFile);
		return false;
	}

	// Copy in chunks; a failed write (e.g. a full settings partition) removes the partial copy.
	const size_t chunk = 1024;
	char *buf = (char *)malloc(chunk);
	bool ok = (buf != NULL);

	while (ok)
	{
		size_t n = fread(buf, 1, chunk, fpSourceFile);
		if (n > 0 && fwrite(buf, 1, n, fpTargetFile) != n)
		{
			ok = false;
		}
		if (n < chunk)
		{
			if (ferror(fpSourceFile))
			{
				ok = false;
			}
			break;
		}
	}
	free(buf);

	// Close The Files. No fsync() needed: FatFS f_close() and LittleFS lfs_file_close() write the file out (sync), and
	// the fclose() error of the target is checked below.
	fclose(fpSourceFile);
	if (fclose(fpTargetFile) != 0)
	{
		ok = false;
	}

	if (!ok)
	{
		ESP_LOGE(TAG, "CopyFile: copying %s to %s failed", input.c_str(), output.c_str());
		unlink(output.c_str());
		return false;
	}

	ESP_LOGD(TAG, "File copied: %s to %s", input.c_str(), output.c_str());

	return true;
}

/* Copy input over output without ever losing output (e.g. a reference image in the settings partition): CopyFile()
 * opens its target with "wb", which truncates it, and removes the partial copy when a write fails, so a failed
 * copy straight over output would delete it. Here the copy goes to "<output>.tmp" on the same file system and is
 * renamed over output only once complete. LittleFS (settings partition) replaces output atomically; FatFS (card)
 * refuses an existing target (EEXIST), so a regular output is removed there first (a short window without it, on
 * the card only). The copy needs room for both files (output and "<output>.tmp") until the rename.
 * False if any step fails; output is then unchanged, except when the FatFS rename fails after output was removed
 * (the complete copy is then left in "<output>.tmp"). wlan.ini (any variant), a directory output and an input that is
 * "<output>.tmp" itself (it would be removed as a leftover) are refused. */
bool CopyFileReplaceWith(string input, string output, file_rename_fn rename_fn)
{
	input = FormatFileName(input);
	output = FormatFileName(output);

	if (isWlanSecretFile(input.c_str()) || isWlanSecretFile(output.c_str()))
	{
		ESP_LOGW(TAG, "CopyFileReplace: wlan.ini must not be copied");
		return false;
	}

	const string tmp = output + ".tmp";
	if (input == tmp) // would unlink the source as a "leftover" below
	{
		ESP_LOGE(TAG, "CopyFileReplace: source %s is the temporary copy of %s, refused", input.c_str(), output.c_str());
		return false;
	}
	unlink(tmp.c_str()); // leftover of an interrupted earlier copy
	if (!CopyFile(input, tmp)) // removes its partial copy itself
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
		ESP_LOGE(TAG, "CopyFileReplace: %s -> %s failed after removing the target: %s, copy kept in %s", tmp.c_str(),
				 output.c_str(), strerror(errno), tmp.c_str());
		return false;
	}
	ESP_LOGE(TAG, "CopyFileReplace: %s -> %s failed: %s, target kept", tmp.c_str(), output.c_str(), strerror(err));
	unlink(tmp.c_str());
	return false;
}

bool CopyFileReplace(string input, string output)
{
	return CopyFileReplaceWith(input, output, rename);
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
		if (!CopyFileReplaceWith(from, to, rename_fn))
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
