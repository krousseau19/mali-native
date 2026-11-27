typedef void *HANDLE; typedef unsigned int UINT; typedef long HRESULT;
typedef struct { unsigned long a; unsigned short b, c; unsigned char d[8]; } GUID;
__declspec(dllimport) void *__stdcall LoadLibraryA(const char *);
__declspec(dllimport) void *__stdcall GetProcAddress(void *, const char *);
__declspec(dllimport) HANDLE __stdcall GetStdHandle(unsigned long);
__declspec(dllimport) int __stdcall WriteFile(HANDLE, const void *, unsigned long, unsigned long *, void *);
__declspec(dllimport) void __stdcall ExitProcess(UINT);
__declspec(dllimport) HANDLE __stdcall CreateFileA(const char*,unsigned long,unsigned long,void*,unsigned long,unsigned long,HANDLE);
__declspec(dllimport) int __stdcall CloseHandle(HANDLE);
static HANDLE out;
static void p(const char *s){unsigned long n=0,l=0;while(s[l])l++;WriteFile(out,s,l,&n,0);}
static void hx(unsigned long v){char b[11]="0x00000000";for(int i=0;i<8;i++){int d=(v>>(28-4*i))&15;b[2+i]=d<10?'0'+d:'a'+d-10;}p(b);}
typedef HRESULT (__stdcall *PFN_CREATE)(void *, int, const GUID *, void **);
static const GUID IID_Dev={0x189819f1,0x1db6,0x4b57,{0xbe,0x54,0x18,0x21,0x33,0x9b,0x85,0xf7}};
typedef HRESULT (__stdcall *PFN_CFS)(void *, int, void *, UINT);
typedef UINT (__stdcall *PFN_REL)(void *);
void mainCRTStartup(void){
  out=CreateFileA("C:\\d3d12test.txt",0x40000000,1,0,2,0x80,0);
  void *m=LoadLibraryA("d3d12.dll"); if(!m){p("LoadLibrary d3d12 failed\n");ExitProcess(1);}
  PFN_CREATE c=(PFN_CREATE)GetProcAddress(m,"D3D12CreateDevice"); if(!c){p("no D3D12CreateDevice\n");ExitProcess(1);}
  int fls[]={0xb000,0xb100,0xc000,0xc100}; const char*fn[]={"11_0","11_1","12_0","12_1"};
  void *dev=0;
  for(int i=0;i<4;i++){void *d=0;HRESULT hr=c(0,fls[i],&IID_Dev,&d);p("D3D12CreateDevice FL ");p(fn[i]);p(" -> hr=");hx(hr);p("\n");
    if(hr>=0&&d){ if(!dev)dev=d; else ((PFN_REL)(*(void***)d)[2])(d);} }
  if(dev){
    PFN_CFS cfs=(PFN_CFS)(*(void***)dev)[13];
    struct{int fl_count;const int*fls;int max;} fl={4,fls,0};
    HRESULT hr=cfs(dev,2,&fl,sizeof(fl)); p("MaxSupportedFeatureLevel=");hx(fl.max);p(" hr=");hx(hr);p("\n");
    int fmts[]={71,74,77,80,83,95,98,28,87,45}; const char*fnm[]={"BC1_UNORM","BC2_UNORM","BC3_UNORM","BC4_UNORM","BC5_UNORM","BC6H_UF16","BC7_UNORM","R8G8B8A8_UNORM","B8G8R8A8_UNORM","D24_UNORM_S8"};
    for(int i=0;i<10;i++){struct{int f;UINT s1,s2;} fs={fmts[i],0,0};hr=cfs(dev,3,&fs,sizeof(fs));p(fnm[i]);p(": hr=");hx(hr);p(" support1=");hx(fs.s1);p("\n");}
  }
  if(dev){
    typedef HRESULT (__stdcall *PFN_CCR)(void*,const void*,int,const void*,int,const void*,const GUID*,void**);
    PFN_CCR ccr=(PFN_CCR)(*(void***)dev)[27];
    static const GUID IID_Res={0x696442be,0xa72e,0x4059,{0xbc,0x79,0x5b,0x5c,0x98,0x04,0x0f,0xad}};
    struct{int type,cpu,pool;UINT cn,vn;} hp={1,0,0,0,0};
    struct{int dim;unsigned long long align,width;UINT height;unsigned short depth,mips;int fmt;UINT sc,sq;int layout,flags;} rd;
    int f2[]={71,77,98,28}; const char*n2[]={"BC1","BC3","BC7","RGBA8"};
    for(int i=0;i<4;i++){rd.dim=3;rd.align=0;rd.width=256;rd.height=256;rd.depth=1;rd.mips=1;rd.fmt=f2[i];rd.sc=1;rd.sq=0;rd.layout=0;rd.flags=0;
      void*r=0;HRESULT hr=ccr(dev,&hp,0,&rd,0x400,0,&IID_Res,&r);p("CreateCommittedResource tex2D 256x256 ");p(n2[i]);p(" -> hr=");hx(hr);p("\n");}
  }
  p("DONE\n"); CloseHandle(out); ExitProcess(0);
}
