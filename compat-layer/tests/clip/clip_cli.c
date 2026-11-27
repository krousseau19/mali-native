#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include "clip_emu.inc.c"
static uint32_t *rd(const char *p, size_t *n){FILE*f=fopen(p,"rb");if(!f)return 0;fseek(f,0,2);long s=ftell(f);rewind(f);uint32_t*w=malloc(s);fread(w,1,s,f);fclose(f);*n=s/4;return w;}
static void wr(const char*p,uint32_t*w,size_t n){FILE*f=fopen(p,"wb");fwrite(w,4,n,f);fclose(f);}
/* usage: clip_cli out_prefix vs.spv [fs.spv] */
int main(int c,char**v){
  size_t nv,nf=0; uint32_t*vs=rd(v[2],&nv),*fs=c>3?rd(v[3],&nf):NULL;
  SpvInfo a,b; spv_parse(&a,vs,nv); 
  if(!fs){fs=(uint32_t*)g_min_fs;nf=sizeof g_min_fs/4;}
  spv_parse(&b,fs,nf);
  uint32_t nclip=a.clip_len, ncull=a.cull_len, maxe=a.max_loc_end>b.max_loc_end?a.max_loc_end:b.max_loc_end;
  uint32_t base=(maxe<=24 && 24+nclip+ncull<=32)?24:maxe;
  printf("VS: model=%u clip_var=%u len=%u cull_len=%u maxloc_end=%u | FS: model=%u clip_var=%u len=%u maxloc_end=%u -> base=%u\n",a.exec_model,a.clip_var,a.clip_len,a.cull_len,a.max_loc_end,b.exec_model,b.clip_var,b.clip_len,b.max_loc_end,base);
  size_t on; char p[256];
  uint32_t*ov=spv_clip_rewrite(&a,base,nclip,ncull,0,&on); snprintf(p,sizeof p,"%s-vs.spv",v[1]); if(ov)wr(p,ov,on); else printf("VS rewrite FAILED\n");
  uint32_t*of=spv_clip_rewrite(&b,base,nclip,ncull,1,&on); snprintf(p,sizeof p,"%s-fs.spv",v[1]); if(of)wr(p,of,on); else printf("FS rewrite FAILED\n");
  return !(ov&&of);
}
