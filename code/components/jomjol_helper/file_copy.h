// File copy / replace / rename (CopyFile, CopyFileReplace, RenameFile: declared in Helper.h).
// No ESP-IDF dependencies: also built by the host tests (test/host), which inject rename() to act like FatFS.
#pragma once

#ifndef FILE_COPY_H
#define FILE_COPY_H

#include <string>

// Also declared in Helper.h
bool CopyFile(std::string input, std::string output);
bool CopyFileReplace(std::string input, std::string output);
bool RenameFile(std::string from, std::string to);

// rename() as the file system does it: 0, or -1 with errno set
typedef int (*file_rename_fn)(const char *from, const char *to);

// CopyFileReplace() / RenameFile() with the rename function given (the firmware passes ::rename). The host
// tests pass one that refuses an existing target with EEXIST like FatFS, or fails with EXDEV like a rename
// across VFS mount points (card <-> settings partition in flash).
bool CopyFileReplaceWith(std::string input, std::string output, file_rename_fn rename_fn);
bool RenameFileWith(std::string from, std::string to, file_rename_fn rename_fn);

// A leftover "<name>.jpg.tmp" of an interrupted CopyFileReplace() of a marker / reference image (e.g. a reboot
// during /editflow?task=copy): ends in ".jpg.tmp" (any case) after a non-empty name. Never a wlan.ini variant
// (isWlanSecretFile: their ".tmp" is recovered by read_wlanini.cpp), never a name with '/'.
bool isLeftoverJpgTmpName(const char *name);

// Boot: removes the regular files directly in dir whose name isLeftoverJpgTmpName() (not in sub folders). Returns
// how many were removed, or -1 if dir cannot be opened. Call it before anything copies into dir.
int RemoveLeftoverJpgTmpFiles(const std::string &dir);

#endif // FILE_COPY_H
