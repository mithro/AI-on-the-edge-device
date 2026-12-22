// Host fake of jomjol_helper/Helper.h: what CImageBasis.cpp uses
#pragma once
#include <cstddef>
#include <string>
std::size_t file_size(const std::string &file_name);
std::string getFileType(std::string filename);
