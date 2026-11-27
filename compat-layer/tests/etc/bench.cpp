#include <chrono>
#include <cstdio>
#include <cstdint>
#include <vector>
#include <cmath>
#include "ProcessDxtc.hpp"
#include "ProcessRGB.hpp"
#include "bc7enc.h"
#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#include "../bcdec.h"
int main(){ const uint32_t W=2048,H=2048; std::vector<uint32_t> img(W*H);
 for(uint32_t y=0;y<H;y++)for(uint32_t x=0;x<W;x++){ img[y*W+x]=(x&255)|(((y*3)&255)<<8)|((((x+y)/3)&255)<<16)|0xFF000000u; }
 bc7enc_compress_block_init(); bc7enc_compress_block_params bp; bc7enc_compress_block_params_init(&bp);
 uint32_t bw=W/4,bh=H/4; std::vector<uint64_t> bc7(bw*bh*2), bc1(bw*bh), etc(bw*bh*2);
 for(uint32_t by=0;by<bh;by++){ CompressBc7(img.data()+by*4*W, bc7.data()+by*bw*2, bw, W, &bp); CompressBc1(img.data()+by*4*W, bc1.data()+by*bw, bw, W);}
 std::vector<uint32_t> strip(W*4);
 for(int f=0;f<2;f++){ auto t0=std::chrono::steady_clock::now();
  for(uint32_t by=0;by<bh;by++){ for(uint32_t bx=0;bx<bw;bx++){ if(f==0) bcdec_bc7((uint8_t*)(bc7.data()+(by*bw+bx)*2), strip.data()+bx*4, W*4); else bcdec_bc1((uint8_t*)(bc1.data()+by*bw+bx), strip.data()+bx*4, W*4);} 
   if(f==0) CompressEtc2Rgba(strip.data(), etc.data()+by*bw*2, bw, W, true); else CompressEtc2Rgb(strip.data(), etc.data()+by*bw, bw, W, true); }
  double s=std::chrono::duration<double>(std::chrono::steady_clock::now()-t0).count();
  printf("%s 2048x2048 -> ETC2 : %.0f ms  (%.0f Mpix/s, 1 coeur)\n", f?"BC1":"BC7", s*1e3, W*H/s/1e6); }
}
