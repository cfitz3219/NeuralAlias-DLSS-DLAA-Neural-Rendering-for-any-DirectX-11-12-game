#pragma once
// The sections and functions of a loaded x64 image.
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>
#include <windows.h>
#include "../../../third_party/minhook/src/hde/hde64.h"

namespace na::scale::x64 {
struct Range { uint32_t start=0, size=0; bool executable=false; };
struct Function { uint32_t start=0, size=0; };
struct Image {
    const uint8_t* bytes=nullptr;
    size_t size=0;
    uint64_t address=0; // runtime base, or preferred base for read-only file inspection
    std::vector<Range> ranges;
    std::vector<Function> functions;
    bool contains(uint32_t r, size_t n, bool code) const {
        if(!bytes || r>size || n>size-r)return false;
        for(const auto& s:ranges)
            if(s.executable==code && r>=s.start && r-s.start<=s.size && n<=s.size-(r-s.start))return true;
        return false;
    }
    template<class T> T read(uint32_t r) const {T v{};if(r<=size && sizeof(v)<=size-r)std::memcpy(&v,bytes+r,sizeof(v));return v;}
};
// Parse an already mapped PE image, without loading or executing game code.
inline Image mapped_image(const uint8_t* bytes, size_t size, uint64_t address) {
    Image image{bytes,size,address,{},{}};
    if(!bytes || size<sizeof(IMAGE_DOS_HEADER))return {};
    const auto dos=image.read<IMAGE_DOS_HEADER>(0);
    if(dos.e_magic!=IMAGE_DOS_SIGNATURE || dos.e_lfanew<0 || size_t(dos.e_lfanew)>size || sizeof(IMAGE_NT_HEADERS64)>size-size_t(dos.e_lfanew))return {};
    const auto nt=image.read<IMAGE_NT_HEADERS64>(uint32_t(dos.e_lfanew));
    if(nt.Signature!=IMAGE_NT_SIGNATURE || nt.FileHeader.Machine!=IMAGE_FILE_MACHINE_AMD64 || nt.OptionalHeader.Magic!=IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
       nt.FileHeader.SizeOfOptionalHeader!=sizeof(IMAGE_OPTIONAL_HEADER64) || nt.OptionalHeader.SizeOfImage!=size || nt.OptionalHeader.NumberOfRvaAndSizes<=IMAGE_DIRECTORY_ENTRY_EXCEPTION)return {};
    const size_t sections=size_t(dos.e_lfanew)+sizeof(IMAGE_NT_HEADERS64);
    if(sections>size || nt.FileHeader.NumberOfSections>(size-sections)/sizeof(IMAGE_SECTION_HEADER))return {};
    for(unsigned i=0;i<nt.FileHeader.NumberOfSections;++i) {
        const auto s=image.read<IMAGE_SECTION_HEADER>(uint32_t(sections+i*sizeof(IMAGE_SECTION_HEADER)));
        if(s.VirtualAddress>size || s.Misc.VirtualSize>size-s.VirtualAddress)return {};
        if((s.Characteristics&IMAGE_SCN_MEM_READ) && !(s.Characteristics&IMAGE_SCN_MEM_DISCARDABLE))image.ranges.push_back({s.VirtualAddress,s.Misc.VirtualSize,(s.Characteristics&IMAGE_SCN_MEM_EXECUTE)!=0});
    }
    const auto d=nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if(!d.Size || d.Size%sizeof(_IMAGE_RUNTIME_FUNCTION_ENTRY) || !image.contains(d.VirtualAddress,d.Size,false))return {};
    for(uint32_t off=0;off<d.Size;off+=sizeof(_IMAGE_RUNTIME_FUNCTION_ENTRY)) {
        const auto f=image.read<_IMAGE_RUNTIME_FUNCTION_ENTRY>(d.VirtualAddress+off);
        if(f.EndAddress<=f.BeginAddress || !image.contains(f.BeginAddress,f.EndAddress-f.BeginAddress,true))return {};
        image.functions.push_back({f.BeginAddress,f.EndAddress-f.BeginAddress});
    }
    return image;
}
}
