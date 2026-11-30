#include "ResourceManager.h"
#include <fstream>
#include <map>
#include <cstdint>
#include <cstring>
namespace {
struct Entry { uint32_t offset, size; };
std::map<std::string, Entry> entries;
std::ifstream archive;
constexpr uint32_t MaxResource=64u*1024u*1024u;
bool U32(std::istream& f,uint32_t& v){unsigned char b[4];if(!f.read(reinterpret_cast<char*>(b),4))return false;v=uint32_t(b[0])|(uint32_t(b[1])<<8)|(uint32_t(b[2])<<16)|(uint32_t(b[3])<<24);return true;}
bool ValidName(const std::string& n){if(n.empty()||n.front()=='/'||n.back()=='/')return false;size_t start=0;for(size_t i=0;i<=n.size();++i){if(i==n.size()||n[i]=='/'){auto part=n.substr(start,i-start);if(part.empty()||part=="."||part=="..")return false;start=i+1;}else {char c=n[i];if(!((c>='a'&&c<='z')||(c>='0'&&c<='9')||c=='_'||c=='-'||c=='.'))return false;}}return true;}
}
bool ResourceManager::Open(const std::string& path){
    entries.clear();archive.close();archive.clear();archive.open(path,std::ios::binary|std::ios::ate);if(!archive)return false;
    auto end=archive.tellg();if(end<16||end>std::streamoff(0x7fffffff))return false;archive.seekg(0);
    char magic[8];uint32_t version=0,count=0;if(!archive.read(magic,8)||std::memcmp(magic,"MC2PDAT\0",8)||!U32(archive,version)||version!=1||!U32(archive,count)||count>16384)return false;
    std::map<std::string,Entry> index;
    for(uint32_t i=0;i<count;++i){uint32_t length=0;Entry e{};if(!U32(archive,length)||!length||length>240||!U32(archive,e.offset)||!U32(archive,e.size)||e.size>MaxResource||uint64_t(e.offset)+e.size>uint64_t(end))return false;std::string name(length,'\0');if(!archive.read(&name[0],length)||!ValidName(name)||!index.emplace(name,e).second)return false;}
    auto dataStart=archive.tellg();if(dataStart<0)return false;for(const auto& item:index)if(item.second.offset<uint64_t(dataStart))return false;
    entries.swap(index);return true;
}
bool ResourceManager::Read(const std::string& name,std::vector<unsigned char>& bytes){
    bytes.clear();auto i=entries.find(name);if(i==entries.end()||!archive.is_open())return false;archive.clear();archive.seekg(i->second.offset);if(!archive)return false;bytes.resize(i->second.size);if(!bytes.empty()&&!archive.read(reinterpret_cast<char*>(bytes.data()),bytes.size())){bytes.clear();return false;}return true;
}
