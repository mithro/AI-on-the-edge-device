// Work files written while a human sets up the camera (reference image, alignment marks, and
// with "SaveAllFiles" rot.jpg in a single step of the alignment setup page). Upstream kept them in
// /sdcard/img_tmp; here they are normal FatFS files in STORAGE_IMG_TMP_DIR (/sdcard/img/tmp, card
// partition 3, which the prep script leaves free space on). Nothing writes there during
// unattended rounds, SaveAllFiles or not: raw.jpg, alg.jpg, alg_roi.jpg and the ROI pictures are
// served from RAM.
// The web URL stays /img_tmp/<name> (server_main.cpp maps it to this directory).
#pragma once
#include <string>

// Create STORAGE_IMG_TMP_DIR if card partition 3 is mounted and the directory is missing.
// False if the partition is not mounted or the directory cannot be made. No card access when the
// partition is not mounted or the card has failed.
bool storage_img_tmp_ensure_dir(void);
// STORAGE_IMG_TMP_DIR "/" name, after storage_img_tmp_ensure_dir().
std::string storage_img_tmp_path(const std::string &name);
// If vfs_path lies in STORAGE_IMG_TMP_DIR, make sure the directory exists (see above) and return
// its result; any other path returns true. For handlers that write a path a web page chose.
bool storage_img_tmp_prepare_for(const std::string &vfs_path);
