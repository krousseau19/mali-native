#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <fcntl.h>
#include <stdio.h>
int main(int c, char **v){ int fd=open(c>1?v[1]:"/dev/dri/renderD128",O_RDWR); struct gbm_device*g=gbm_create_device(fd);
 printf("gbm backend: %s\n", g?gbm_device_get_backend_name(g):"NULL"); if(!g) return 1;
 EGLDisplay d=eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR,g,NULL); EGLint ma,mi; if(!eglInitialize(d,&ma,&mi)){printf("eglInitialize FAIL 0x%x\n",eglGetError());return 1;}
 printf("EGL %d.%d vendor=%s\n",ma,mi,eglQueryString(d,EGL_VENDOR)); eglBindAPI(EGL_OPENGL_ES_API);
 EGLint ca[]={EGL_CONTEXT_CLIENT_VERSION,2,EGL_NONE}; EGLContext x=eglCreateContext(d,EGL_NO_CONFIG_KHR,EGL_NO_CONTEXT,ca);
 if(!x||!eglMakeCurrent(d,EGL_NO_SURFACE,EGL_NO_SURFACE,x)){printf("context FAIL 0x%x\n",eglGetError());return 1;}
 printf("GL_RENDERER=%s\n",glGetString(GL_RENDERER));
 struct gbm_bo*bo=gbm_bo_create(g,1920,1080,GBM_FORMAT_XRGB8888,GBM_BO_USE_RENDERING); printf("gbm_bo_create: %s\n",bo?"OK":"FAIL");
 bo=gbm_bo_create(g,1920,1080,GBM_FORMAT_XRGB8888,GBM_BO_USE_RENDERING|GBM_BO_USE_LINEAR); printf("gbm_bo_create LINEAR: %s\n",bo?"OK":"FAIL");
 if(bo){int fd=gbm_bo_get_fd(bo); printf("  fd=%d modifier=0x%llx stride=%u\n",fd,(unsigned long long)gbm_bo_get_modifier(bo),gbm_bo_get_stride(bo));}
 uint64_t lin=0; bo=gbm_bo_create_with_modifiers2(g,1920,1080,GBM_FORMAT_XRGB8888,&lin,1,GBM_BO_USE_RENDERING); printf("gbm_bo_create_with_modifiers2(LINEAR): %s\n",bo?"OK":"FAIL");
 if(bo){int fd=gbm_bo_get_fd(bo); printf("  fd=%d modifier=0x%llx stride=%u\n",fd,(unsigned long long)gbm_bo_get_modifier(bo),gbm_bo_get_stride(bo));}
 return 0;}
