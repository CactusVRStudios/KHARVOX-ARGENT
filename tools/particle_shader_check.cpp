// Offline check for the GPU-particle lighting shader rule (4970a593554208ba):
// runs the layer's real stereoSource/compileStereoShader path on a SPIR-V file
// and writes the generated GLSL and SPIR-V next to the given output prefix.
#include "../src/sfs/ShaderCompiler.h"
#include "../src/sfs/ShaderIdentity.h"
#include <fstream>
#include <iostream>
#include <iterator>
#include <cstring>
using namespace argent::sfs;
using kharvox::sfs::profileHash;using kharvox::sfs::shaderKey;
int main(int argc,char** argv){
 if(argc<3){std::cerr<<"usage: particle_shader_check in.spv outPrefix [projectionBinding]\n";return 2;}
 std::ifstream in(argv[1],std::ios::binary);std::vector<char> bytes((std::istreambuf_iterator<char>(in)),{});
 std::vector<uint32_t> words(bytes.size()/4);std::memcpy(words.data(),bytes.data(),words.size()*4);
 const auto hash=profileHash(words.data(),uint32_t(words.size()*4));std::cout<<"profile="<<shaderKey(hash)<<"\n";
 ShaderOptions o;o.set=0;o.binding=argc>3?uint32_t(std::stoul(argv[3])):25u;o.computeStereo=false;o.vk3dShader=hash;
 try{
  const auto source=stereoSource(words,o);std::ofstream(std::string(argv[2])+".comp")<<source;
  const auto out=compileStereoShader(words,o);
  std::ofstream(std::string(argv[2])+".spv",std::ios::binary).write(reinterpret_cast<const char*>(out.data()),out.size()*4);
  std::cout<<"ok words="<<out.size()<<"\n";
 }catch(const std::exception& e){std::cerr<<"FAILED: "<<e.what()<<"\n";return 1;}
 return 0;
}
