#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define BCDEC_IMPLEMENTATION
#define BCDEC_STATIC
#define BCDEC_BC4BC5_PRECISE
#include "bcdec.h"
#define CK(x) do{VkResult r_=(x); if(r_){printf("FAIL %s = %d (line %d)\n",#x,r_,__LINE__); exit(1);} }while(0)
static VkDevice dev; static VkPhysicalDeviceMemoryProperties mp;
static uint32_t mtype(uint32_t bits, VkMemoryPropertyFlags f){for(uint32_t i=0;i<mp.memoryTypeCount;i++) if((bits>>i&1)&&(mp.memoryTypes[i].propertyFlags&f)==f) return i; return 0;}
static void mkbuf(VkDeviceSize sz, VkBufferUsageFlags u, VkBuffer*b, VkDeviceMemory*m, void**p){
  VkBufferCreateInfo bi={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=sz,.usage=u};CK(vkCreateBuffer(dev,&bi,0,b));
  VkMemoryRequirements r;vkGetBufferMemoryRequirements(dev,*b,&r);
  VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=r.size,.memoryTypeIndex=mtype(r.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
  CK(vkAllocateMemory(dev,&ai,0,m));CK(vkBindBufferMemory(dev,*b,*m,0));CK(vkMapMemory(dev,*m,0,VK_WHOLE_SIZE,0,p));}
typedef struct{VkFormat f;const char*n;int bb,tb,kind,sgn;}F;
int main(void){
  VkApplicationInfo app={.sType=VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_3};
  VkInstanceCreateInfo ici={.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};
  VkInstance inst;CK(vkCreateInstance(&ici,0,&inst));uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(inst,&n,&pd);
  vkGetPhysicalDeviceMemoryProperties(pd,&mp);
  VkPhysicalDeviceFeatures feat;vkGetPhysicalDeviceFeatures(pd,&feat);printf("textureCompressionBC=%d\n",feat.textureCompressionBC);
  float pr=1;VkDeviceQueueCreateInfo q={.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
  VkPhysicalDeviceFeatures en={.textureCompressionBC=VK_TRUE};
  VkDeviceCreateInfo dci={.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&q,.pEnabledFeatures=&en};
  CK(vkCreateDevice(pd,&dci,0,&dev));VkQueue queue;vkGetDeviceQueue(dev,0,0,&queue);
  VkCommandPoolCreateInfo cpi={.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.flags=VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};VkCommandPool pool;CK(vkCreateCommandPool(dev,&cpi,0,&pool));
  VkCommandBufferAllocateInfo cai={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,.commandBufferCount=1};VkCommandBuffer cb;CK(vkAllocateCommandBuffers(dev,&cai,&cb));
  F fs[]={{VK_FORMAT_BC1_RGBA_UNORM_BLOCK,"BC1",8,4,1,0},{VK_FORMAT_BC3_SRGB_BLOCK,"BC3_SRGB",16,4,3,0},{VK_FORMAT_BC4_SNORM_BLOCK,"BC4_SNORM",8,1,4,1},
          {VK_FORMAT_BC5_UNORM_BLOCK,"BC5",16,2,5,0},{VK_FORMAT_BC6H_UFLOAT_BLOCK,"BC6H_U",16,8,6,0},{VK_FORMAT_BC6H_SFLOAT_BLOCK,"BC6H_S",16,8,6,1},{VK_FORMAT_BC7_UNORM_BLOCK,"BC7",16,4,7,0}};
  int fails=0;
  for(unsigned fi=0;fi<sizeof fs/sizeof*fs;fi++){F*f=&fs[fi];
    VkFormatProperties fp;vkGetPhysicalDeviceFormatProperties(pd,f->f,&fp);
    const uint32_t W_=70,H_=38,L=2,RL=80,IH=40;const VkDeviceSize OFF=256;
    VkImageCreateInfo ic={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,.imageType=VK_IMAGE_TYPE_2D,.format=f->f,.extent={W_,H_,1},.mipLevels=1,.arrayLayers=L,.samples=1,.tiling=VK_IMAGE_TILING_OPTIMAL,.usage=VK_IMAGE_USAGE_SAMPLED_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    VkImage img;VkResult r=vkCreateImage(dev,&ic,0,&img);
    if(r){printf("%-10s features=0x%x createImage=%d FAIL\n",f->n,fp.optimalTilingFeatures,r);fails++;continue;}
    VkMemoryRequirements ir;vkGetImageMemoryRequirements(dev,img,&ir);VkMemoryAllocateInfo ai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=ir.size,.memoryTypeIndex=mtype(ir.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
    VkDeviceMemory im;CK(vkAllocateMemory(dev,&ai,0,&im));CK(vkBindImageMemory(dev,img,im,0));
    VkImageViewCreateInfo vci={.sType=VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=img,.viewType=VK_IMAGE_VIEW_TYPE_2D_ARRAY,.format=f->f,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,L}};
    VkImageView view;CK(vkCreateImageView(dev,&vci,0,&view));
    size_t bpr=(RL+3)/4,rows=(IH+3)/4,slice=bpr*rows*f->bb,srcsz=OFF+slice*L;
    VkBuffer sb,rb;VkDeviceMemory sm,rm;uint8_t*sp,*rp;size_t rbsz=(size_t)W_*H_*L*f->tb;
    mkbuf(srcsz,VK_BUFFER_USAGE_TRANSFER_SRC_BIT,&sb,&sm,(void**)&sp);mkbuf(rbsz,VK_BUFFER_USAGE_TRANSFER_DST_BIT,&rb,&rm,(void**)&rp);
    srand(1234+fi);for(size_t i=0;i<srcsz;i++)sp[i]=rand();
    if(f->kind==7) for(size_t i=OFF;i<srcsz;i+=16) sp[i]|= (i/16)%8==7?0:0; /* keep random modes */
    memset(rp,0xCD,rbsz);
    for(int pass=0;pass<2;pass++){ /* record twice to exercise reset path */
    VkCommandBufferBeginInfo bi={.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};CK(vkBeginCommandBuffer(cb,&bi));
    VkImageMemoryBarrier b1={.sType=VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,.srcAccessMask=0,.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED,.newLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,.srcQueueFamilyIndex=~0u,.dstQueueFamilyIndex=~0u,.image=img,.subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,L}};
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,0,0,0,1,&b1);
    VkBufferImageCopy c={.bufferOffset=OFF,.bufferRowLength=RL,.bufferImageHeight=IH,.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,L},.imageExtent={W_,H_,1}};
    vkCmdCopyBufferToImage(cb,sb,img,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&c);
    VkImageMemoryBarrier b2=b1;b2.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;b2.dstAccessMask=VK_ACCESS_TRANSFER_READ_BIT;b2.oldLayout=VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;b2.newLayout=VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,0,0,0,1,&b2);
    VkBufferImageCopy c2={.bufferOffset=0,.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,L},.imageExtent={W_,H_,1}};
    vkCmdCopyImageToBuffer(cb,img,VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,rb,1,&c2);
    CK(vkEndCommandBuffer(cb));
    VkSubmitInfo si={.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.commandBufferCount=1,.pCommandBuffers=&cb};CK(vkQueueSubmit(queue,1,&si,0));CK(vkQueueWaitIdle(queue));
    }
    /* reference decode */
    size_t bad=0,tot=0;uint8_t t8[4*4*8];uint16_t t6[48];
    for(uint32_t l=0;l<L;l++)for(uint32_t by=0;by<(H_+3)/4;by++)for(uint32_t bx=0;bx<(W_+3)/4;bx++){
      const uint8_t*blk=sp+OFF+l*slice+by*bpr*f->bb+bx*f->bb;int pitch=4*f->tb;
      switch(f->kind){case 1:bcdec_bc1(blk,t8,pitch);break;case 3:bcdec_bc3(blk,t8,pitch);break;case 4:bcdec_bc4(blk,t8,pitch,1);break;case 5:bcdec_bc5(blk,t8,pitch,0);break;case 7:bcdec_bc7(blk,t8,pitch);break;
        case 6:{bcdec_bc6h_half(blk,t6,12,f->sgn);uint16_t*o=(uint16_t*)t8;for(int t=0;t<16;t++){o[t*4]=t6[t*3];o[t*4+1]=t6[t*3+1];o[t*4+2]=t6[t*3+2];o[t*4+3]=0x3C00;}}break;}
      for(int yy=0;yy<4;yy++)for(int xx=0;xx<4;xx++){uint32_t x=bx*4+xx,y=by*4+yy;if(x>=W_||y>=H_)continue;tot++;
        if(memcmp(rp+((size_t)l*H_*W_+(size_t)y*W_+x)*f->tb,t8+(yy*4+xx)*f->tb,f->tb))bad++;}}
    printf("%-10s features=0x%04x  %zu/%zu texels mismatched  -> %s\n",f->n,fp.optimalTilingFeatures,bad,tot,bad?"FAIL":"OK");
    if(bad)fails++;
    vkDestroyImageView(dev,view,0);vkDestroyImage(dev,img,0);vkFreeMemory(dev,im,0);vkDestroyBuffer(dev,sb,0);vkFreeMemory(dev,sm,0);vkDestroyBuffer(dev,rb,0);vkFreeMemory(dev,rm,0);
  }
  vkFreeCommandBuffers(dev,pool,1,&cb);vkDestroyCommandPool(dev,pool,0);vkDestroyDevice(dev,0);vkDestroyInstance(inst,0);
  printf(fails?"RESULT: %d FAIL\n":"RESULT: ALL OK\n",fails);return fails;}
