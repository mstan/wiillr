/* SPDX-License-Identifier: MIT */
#include "wiillr/system_backup.h"
#include <recomp_persistence/atomic_file.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace {
template<size_t Size> struct Secret {
    std::array<unsigned char,Size> bytes{};
    ~Secret() { for(volatile unsigned char& value:bytes)value=0; }
};
void require(bool condition,const char* message) {
    if(!condition)throw std::runtime_error(message);
}
void read_key(const char* source,Secret<16>& key) {
    require(source && *source,"Choose your Wii system backup.");
    const std::filesystem::path path(reinterpret_cast<const char8_t*>(source));
    constexpr uint64_t nand_bytes=0x21000000ull;
    require(std::filesystem::is_regular_file(path) &&
        std::filesystem::file_size(path)==nand_bytes+0x400,
        "Choose an original BootMii nand.bin with its appended system backup.");
    std::ifstream file(path,std::ios::binary);
    require(bool(file),"The Wii system backup could not be opened.");
    Secret<0x400> footer;
    file.seekg(nand_bytes);
    require(bool(file.read(reinterpret_cast<char*>(footer.bytes.data()),footer.bytes.size())) &&
        std::memcmp(footer.bytes.data(),"BackupMii v1",12)==0,
        "This file does not contain a supported BootMii system backup.");
    // BootMii adds a 0x100-byte creator header before OTP. MINI's documented
    // otp_t places the common key after the 20-byte boot1 hash; no key value
    // is present here: https://github.com/fail0verflow/mini/blob/master/crypto.h
    std::copy_n(footer.bytes.data()+0x100+20,key.bytes.size(),key.bytes.data());
    require(!std::all_of(key.bytes.begin(),key.bytes.end(),[](auto b){return b==0;}) &&
        !std::all_of(key.bytes.begin(),key.bytes.end(),[](auto b){return b==255;}),
        "The selected Wii backup has no usable system data.");
}
template<class F> bool checked(F operation,char* error,size_t capacity) {
    try { operation();if(error && capacity)*error=0;return true; }
    catch(const std::exception& failure) {
        if(error && capacity)std::snprintf(error,capacity,"%s",failure.what());
        return false;
    }
}
}
extern "C" bool wii_system_backup_check(const char* source,char* error,size_t capacity) {
    return checked([&]{Secret<16> key;read_key(source,key);},error,capacity);
}
extern "C" bool wii_system_backup_import(const char* source,const char* destination,
                                         char* error,size_t capacity) {
    return checked([&]{
        require(destination && *destination,"The player preferences folder is unavailable.");
        Secret<16> key;read_key(source,key);
        require(recomp_atomic_file_store(destination,key.bytes.data(),key.bytes.size()),
                "The Wii system data could not be saved to player preferences.");
    },error,capacity);
}
