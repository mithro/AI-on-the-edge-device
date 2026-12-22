// File copy / replace / rename (CopyFile, CopyFileReplace, RenameFile: declared in Helper.h).
// No ESP-IDF dependencies: also built by the host tests (test/host), which inject rename() to act like FatFS.
#pragma once

#ifndef FILE_COPY_H
#define FILE_COPY_H

#include <stdio.h>
#include <string>

// Also declared in Helper.h
bool CopyFile(std::string input, std::string output);
bool CopyFileReplace(std::string input, std::string output);
bool RenameFile(std::string from, std::string to);

// CopyFileReplace() with the reason of a failure in *error (may be NULL): 0 on success, else an errno value; ENOSPC
// when the copy did not fit (the target file system has no room for "<output>.tmp" next to output), EPERM for a
// refused input / output (wlan.ini, input == "<output>.tmp"). Output is kept as CopyFileReplace() describes.
bool CopyFileReplace(std::string input, std::string output, int *error);

// rename() as the file system does it: 0, or -1 with errno set
typedef int (*file_rename_fn)(const char *from, const char *to);

// CopyFileReplace() / RenameFile() with the rename function given (the firmware passes ::rename). The host
// tests pass one that refuses an existing target with EEXIST like FatFS, or fails with EXDEV like a rename
// across VFS mount points (card <-> settings partition in flash).
bool CopyFileReplaceWith(std::string input, std::string output, file_rename_fn rename_fn, int *error = NULL);
bool RenameFileWith(std::string from, std::string to, file_rename_fn rename_fn);

// fwrite() / fclose() of the target as CopyFile() / CopyFileReplace() use them (the firmware: always fwrite /
// fclose).
typedef size_t (*file_write_fn)(const void *buf, size_t size, size_t count, FILE *f);
typedef int (*file_close_fn)(FILE *f);

#ifndef ESP_PLATFORM
// Host tests only (not in the firmware): pass a write that fails (e.g. a short write with errno ENOSPC, like a full
// settings partition), or a close that fails (it must still close f, e.g. fclose() and then EOF with errno ENOSPC:
// the last buffered data is written at the close); NULL restores fwrite() / fclose().
void file_copy_set_write_fn_for_test(file_write_fn fn);
void file_copy_set_close_fn_for_test(file_close_fn fn);
#endif

// A leftover "<name>.jpg.tmp" of an interrupted CopyFileReplace() of a marker / reference image (e.g. a reboot
// during /editflow?task=copy): ends in ".jpg.tmp" (any case) after a non-empty name. Never a wlan.ini variant
// (isWlanSecretFile: their ".tmp" is recovered by read_wlanini.cpp), never a name with '/'.
bool isLeftoverJpgTmpName(const char *name);

// Boot: removes the regular files directly in dir whose name isLeftoverJpgTmpName() (not in sub folders). Returns
// how many were removed, or -1 if dir cannot be opened. Call it before anything copies into dir.
int RemoveLeftoverJpgTmpFiles(const std::string &dir);

#endif // FILE_COPY_H
