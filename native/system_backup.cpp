/* SPDX-License-Identifier: MIT */
#include "wiillr/system_backup.h"
#include <recomp_persistence/atomic_file.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <cctype>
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
void read_common_key(const char* source,Secret<16>& key) {
    require(source && *source,"Select your Wii common key file first.");
    const auto path=std::filesystem::u8path(source);
    require(std::filesystem::is_regular_file(path),"The common key file could not be opened.");
    const auto size=std::filesystem::file_size(path);
    if(size==0x21000400ull){read_key(source,key);return;}
    require(size==16 || (size>=32 && size<=128),"Use a 16-byte common key file or its 32-digit hexadecimal text.");
    Secret<128> input;std::ifstream file(path,std::ios::binary);
    require(bool(file.read(reinterpret_cast<char*>(input.bytes.data()),size)),"The common key file could not be read.");
    if(size==16){std::copy_n(input.bytes.data(),16,key.bytes.data());return;}
    unsigned digits=0;
    for(size_t n=0;n<size;++n) {
        const unsigned char c=input.bytes[n];if(std::isspace(c))continue;
        const int value=c>='0' && c<='9'?c-'0':c>='a' && c<='f'?c-'a'+10:c>='A' && c<='F'?c-'A'+10:-1;
        require(value>=0 && digits<32,"The common key must contain exactly 32 hexadecimal digits.");
        key.bytes[digits/2]=static_cast<unsigned char>((key.bytes[digits/2]<<4)|value);++digits;
    }
    require(digits==32,"The common key must contain exactly 32 hexadecimal digits.");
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
extern "C" bool wii_common_key_check(const char* source,char* error,size_t capacity) {
    return checked([&]{Secret<16> key;read_common_key(source,key);},error,capacity);
}
extern "C" bool wii_common_key_import(const char* source,const char* destination,char* error,size_t capacity) {
    return checked([&]{
        require(destination && *destination,"The player preferences folder is unavailable.");
        Secret<16> key;read_common_key(source,key);
        const auto input=std::filesystem::u8path(source),output=std::filesystem::u8path(destination);
        if(std::filesystem::exists(output) && std::filesystem::equivalent(input,output)) {
            require(std::filesystem::file_size(input)==16,"Select a separate original key file for import.");
            return; // An already-normalized cached key needs no source rewrite.
        }
        require(recomp_atomic_file_store(destination,key.bytes.data(),key.bytes.size()),"The common key could not be saved to player preferences.");
    },error,capacity);
}
