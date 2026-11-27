// framecopy: CPU cost of copying one 1920x1080 RGBA image (WSI SHM path) per memory type and thread count
#include <vulkan/vulkan.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#define CK(x) do{VkResult r_=(x); if(r_){fprintf(stderr,"%s -> %d\n",#x,r_);exit(1);}}while(0)
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec*1e-9;}
typedef struct{char*s,*d;size_t n;}J;
static void*w(void*a){J*j=a;memcpy(j->d,j->s,j->n);return 0;}
static void mcopy(char*d,char*s,size_t n,int th){pthread_t t[8];J j[8];size_t c=n/th;for(int i=0;i<th;i++){j[i]=(J){s+i*c,d+i*c,c};pthread_create(&t[i],0,w,&j[i]);}for(int i=0;i<th;i++)pthread_join(t[i],0);}
int main(void){
 VkApplicationInfo app={VK_STRUCTURE_TYPE_APPLICATION_INFO,.apiVersion=VK_API_VERSION_1_1};
 VkInstanceCreateInfo ii={VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,.pApplicationInfo=&app};VkInstance in;CK(vkCreateInstance(&ii,0,&in));
 uint32_t n=1;VkPhysicalDevice pd;vkEnumeratePhysicalDevices(in,&n,&pd);
 float pr=1;VkDeviceQueueCreateInfo qi={VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,.queueCount=1,.pQueuePriorities=&pr};
 VkDeviceCreateInfo di={VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,.queueCreateInfoCount=1,.pQueueCreateInfos=&qi};VkDevice dev;CK(vkCreateDevice(pd,&di,0,&dev));
 size_t sz=1920*1080*4; char*dst=aligned_alloc(4096,sz); memset(dst,0,sz);
 for(int ty=0;ty<2;ty++){
  VkMemoryAllocateInfo ai={VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,.allocationSize=sz,.memoryTypeIndex=ty};VkDeviceMemory m;CK(vkAllocateMemory(dev,&ai,0,&m));
  char*p;CK(vkMapMemory(dev,m,0,VK_WHOLE_SIZE,0,(void**)&p));memset(p,3,sz);
  VkMappedMemoryRange r={VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,.memory=m,.size=VK_WHOLE_SIZE};
  if(ty==1)vkFlushMappedMemoryRanges(dev,1,&r);
  double t=now();for(int i=0;i<20;i++)if(ty==1)vkInvalidateMappedMemoryRanges(dev,1,&r);double inv=(now()-t)/20;
  for(int th=1;th<=4;th*=2){t=now();for(int i=0;i<20;i++){if(ty==1)vkInvalidateMappedMemoryRanges(dev,1,&r);mcopy(dst,p,sz,th);}
   printf("type %d %s threads %d : %.2f ms/frame (invalidate %.2f ms)\n",ty,ty?"CACHED  ":"COHERENT",th,(now()-t)/20*1e3,ty?inv*1e3:0);}
  vkFreeMemory(dev,m,0);}
 return 0;}
