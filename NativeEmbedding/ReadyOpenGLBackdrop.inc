/* SPDX-License-Identifier: GPL-3.0-only */
/* Native GL only. No game pixels leave the GPU; no work is encoded at opacity0.
 * The existing drawable is sampled via a640px staging image into two320px
 * filter images and composited in
 * place before its original swap. Metal/Wine presentation is not intercepted. */
#import <dlfcn.h>
#import "ReadyCursorImage.h"
#include "RHGOverlayTransition.h"

typedef void(*RNWGLGen)(GLsizei,GLuint*);
typedef void(*RNWGLDelete)(GLsizei,const GLuint*);
typedef void(*RNWGLBind)(GLenum,GLuint);
typedef void(*RNWGLBindVAO)(GLuint);
typedef void(*RNWGLAttach)(GLenum,GLenum,GLenum,GLuint,GLint);
typedef GLenum(*RNWGLStatus)(GLenum);
typedef void(*RNWGLBlit)(GLint,GLint,GLint,GLint,GLint,GLint,GLint,GLint,GLbitfield,GLenum);
typedef void(*RNWGLIndexedEnable)(GLenum,GLuint);
typedef GLboolean(*RNWGLIndexedIsEnabled)(GLenum,GLuint);
typedef void(*RNWGLIndexedBoolean)(GLenum,GLuint,GLboolean*);
typedef void(*RNWGLIndexedInteger)(GLenum,GLuint,GLint*);
typedef void(*RNWGLIndexedMask)(GLuint,GLboolean,GLboolean,GLboolean,GLboolean);
typedef void(*RNWGLIndexedBlend)(GLuint,GLenum,GLenum,GLenum,GLenum);
typedef void(*RNWGLIndexedEquation)(GLuint,GLenum,GLenum);
typedef GLboolean(*RNWGLTestFence)(GLuint);
typedef void(*RNWGLSetFence)(GLuint);

typedef struct {
 RNWGLGen genFBO,genVAO,genFence;RNWGLDelete deleteFBO,deleteVAO,deleteFence;
 RNWGLBind bindFBO;RNWGLBindVAO bindVAO;RNWGLAttach attach;RNWGLStatus status;RNWGLBlit blit;
 RNWGLIndexedEnable enableIndexed,disableIndexed;RNWGLIndexedIsEnabled isEnabledIndexed;
 RNWGLIndexedBoolean getBooleanIndexed;RNWGLIndexedInteger getIntegerIndexed;RNWGLIndexedMask maskIndexed;
 RNWGLIndexedBlend blendIndexed;RNWGLIndexedEquation equationIndexed;
 RNWGLSetFence setFence;RNWGLTestFence testFence;
}RNWGLAPI;
static BOOL rnwGLHasExtension(NSString*extensions,NSString*name){return [[@" "stringByAppendingString:[extensions stringByAppendingString:@" "]]containsString:[@" "stringByAppendingString:[name stringByAppendingString:@" "]]];}
static void*rnwGLSymbol(const char*name){return dlsym(RTLD_DEFAULT,name);}

#define RNW_GL_FLAGS 13
static const GLenum rnwGLFlags[RNW_GL_FLAGS]={GL_SCISSOR_TEST,GL_DEPTH_TEST,GL_STENCIL_TEST,GL_CULL_FACE,GL_COLOR_LOGIC_OP,GL_DITHER,GL_MULTISAMPLE,GL_SAMPLE_ALPHA_TO_COVERAGE,GL_SAMPLE_COVERAGE,GL_POLYGON_OFFSET_FILL,GL_POLYGON_OFFSET_LINE,GL_POLYGON_OFFSET_POINT,GL_DEPTH_CLAMP};
typedef struct {
 GLint program,drawFBO,readFBO,vao,arrayBuffer,unpackBuffer,activeTexture,texture0,sampler0,viewport[4],polygon[2];
 GLint blendSrcRGB,blendDstRGB,blendSrcAlpha,blendDstAlpha,blendEquationRGB,blendEquationAlpha;
 GLboolean flags[RNW_GL_FLAGS],mask[4],blend,srgb,alphaTest,clip[8];GLint clipCount;
}RNWGLSavedState;

@interface RNWGLBackdrop:NSObject {
 CGLContextObj _context;RNWGLAPI _api;BOOL _core,_indexed,_indexedFactors,_samplers,_srgb,_transformFeedbackQuery,_prepared,_failed;
 GLuint _cursorProgram,_cursorTexture;NSData*_cursorImage;
 GLuint _hudProgram,_hudTexture;
 GLuint _programBlur,_programComposite,_vao,_vbo,_fbo[2],_texture[2],_stageFBO,_stageTexture,_appleFence;GLsync _fence;
 GLint _blurSource,_blurStep,_compositeSource,_compositeOpacity;GLsizei _width,_height,_stageWidth,_stageHeight;
 uint64_t _encodedFrames,_sampledPixels,_stageSampledPixels;
}
@property(nonatomic,readonly)BOOL prepared;
@property(nonatomic,readonly)uint64_t encodedFrames,sampledPixels,stageSampledPixels;
-(instancetype)initWithContext:(CGLContextObj)context;
-(BOOL)prepare;
-(BOOL)encodeWidth:(GLsizei)width height:(GLsizei)height opacity:(float)opacity;
-(BOOL)cursorImage:(NSData*)image x:(double)x y:(double)y canvas:(CGSize)canvas width:(GLsizei)width height:(GLsizei)height;
-(BOOL)drawHUDWithPixels:(const uint8_t*)pixels width:(GLsizei)hudW height:(GLsizei)hudH screenWidth:(GLsizei)width screenHeight:(GLsizei)height;
-(void)beginCompletion;
/*1 complete,0 pending,-1 unsupported/error. Never waits for the GPU.*/
-(int)completion;
-(void)clearCompletion;
@end
@implementation RNWGLBackdrop
-(instancetype)initWithContext:(CGLContextObj)context{if((self=[super init])){_context=context;if(context)CGLRetainContext(context);}return self;}
-(void)dealloc{
 if(!_context)return;
 CGLContextObj previous=CGLGetCurrentContext(),cleanup=NULL;BOOL original=previous==_context,available=original;
 BOOL resources=_cursorProgram||_cursorTexture||_hudProgram||_hudTexture||_programBlur||_programComposite||_vbo||_texture[0]||_texture[1]||_stageTexture||_fence;
 if(resources&&!available&&CGLCreateContext(CGLGetPixelFormat(_context),_context,&cleanup)==kCGLNoError&&cleanup){available=CGLSetCurrentContext(cleanup)==kCGLNoError;}
 if(resources&&available){
  if(_cursorProgram)glDeleteProgram(_cursorProgram);if(_cursorTexture)glDeleteTextures(1,&_cursorTexture);
  if(_hudProgram)glDeleteProgram(_hudProgram);if(_hudTexture)glDeleteTextures(1,&_hudTexture);
  if(_fence)glDeleteSync(_fence);if(_programBlur)glDeleteProgram(_programBlur);if(_programComposite)glDeleteProgram(_programComposite);if(_vbo)glDeleteBuffers(1,&_vbo);glDeleteTextures(2,_texture);if(_stageTexture)glDeleteTextures(1,&_stageTexture);
  if(original){if(_api.deleteFBO){_api.deleteFBO(2,_fbo);if(_stageFBO)_api.deleteFBO(1,&_stageFBO);}if(_vao&&_api.deleteVAO)_api.deleteVAO(1,&_vao);if(_appleFence&&_api.deleteFence)_api.deleteFence(1,&_appleFence);}
 }
 if(cleanup){CGLSetCurrentContext(previous);CGLReleaseContext(cleanup);}CGLReleaseContext(_context);
}
-(BOOL)prepared{return _prepared;}
-(uint64_t)encodedFrames{return _encodedFrames;}
-(uint64_t)sampledPixels{return _sampledPixels;}
-(uint64_t)stageSampledPixels{return _stageSampledPixels;}
-(BOOL)loadAPI{
 const char*version=(const char*)glGetString(GL_VERSION);if(!version)return NO;
 int major=0,minor=0;if(sscanf(version,"%d.%d",&major,&minor)!=2||major<2)return NO;_core=major>=3;
 NSString*extensions=@"";
 if(!_core){const char*raw=(const char*)glGetString(GL_EXTENSIONS);extensions=raw?@(raw):@"";
  if(!rnwGLHasExtension(extensions,@"GL_EXT_framebuffer_object")||!rnwGLHasExtension(extensions,@"GL_EXT_framebuffer_blit")||!rnwGLHasExtension(extensions,@"GL_APPLE_vertex_array_object")||!rnwGLHasExtension(extensions,@"GL_APPLE_fence"))return NO;}
 #define RNW_LOAD(field,core,legacy) _api.field=(__typeof__(_api.field))rnwGLSymbol(_core?core:legacy)
 RNW_LOAD(genFBO,"glGenFramebuffers","glGenFramebuffersEXT");RNW_LOAD(deleteFBO,"glDeleteFramebuffers","glDeleteFramebuffersEXT");RNW_LOAD(bindFBO,"glBindFramebuffer","glBindFramebufferEXT");RNW_LOAD(attach,"glFramebufferTexture2D","glFramebufferTexture2DEXT");RNW_LOAD(status,"glCheckFramebufferStatus","glCheckFramebufferStatusEXT");RNW_LOAD(blit,"glBlitFramebuffer","glBlitFramebufferEXT");
 RNW_LOAD(genVAO,"glGenVertexArrays","glGenVertexArraysAPPLE");RNW_LOAD(deleteVAO,"glDeleteVertexArrays","glDeleteVertexArraysAPPLE");RNW_LOAD(bindVAO,"glBindVertexArray","glBindVertexArrayAPPLE");
 RNW_LOAD(enableIndexed,"glEnablei","glEnableIndexedEXT");RNW_LOAD(disableIndexed,"glDisablei","glDisableIndexedEXT");RNW_LOAD(isEnabledIndexed,"glIsEnabledi","glIsEnabledIndexedEXT");RNW_LOAD(getBooleanIndexed,"glGetBooleani_v","glGetBooleanIndexedvEXT");RNW_LOAD(getIntegerIndexed,"glGetIntegeri_v","glGetIntegerIndexedvEXT");RNW_LOAD(maskIndexed,"glColorMaski","glColorMaskIndexedEXT");
 RNW_LOAD(blendIndexed,"glBlendFuncSeparatei","glBlendFuncSeparateiARB");RNW_LOAD(equationIndexed,"glBlendEquationSeparatei","glBlendEquationSeparateiARB");
 #undef RNW_LOAD
 _indexed=_core||rnwGLHasExtension(extensions,@"GL_EXT_draw_buffers2");
 _indexedFactors=major>=4||(!_core&&rnwGLHasExtension(extensions,@"GL_ARB_draw_buffers_blend"));
 _samplers=major>3||(major==3&&minor>=3);_srgb=_core||rnwGLHasExtension(extensions,@"GL_EXT_framebuffer_sRGB");_transformFeedbackQuery=major>=4;
 if(!_core){_api.genFence=rnwGLSymbol("glGenFencesAPPLE");_api.deleteFence=rnwGLSymbol("glDeleteFencesAPPLE");_api.setFence=rnwGLSymbol("glSetFenceAPPLE");_api.testFence=rnwGLSymbol("glTestFenceAPPLE");}
 return _api.genFBO&&_api.deleteFBO&&_api.bindFBO&&_api.attach&&_api.status&&_api.blit&&_api.genVAO&&_api.deleteVAO&&_api.bindVAO&&
  (!_indexed||(_api.enableIndexed&&_api.disableIndexed&&_api.isEnabledIndexed&&_api.getBooleanIndexed&&_api.maskIndexed))&&
  (!_indexedFactors||(_api.getIntegerIndexed&&_api.blendIndexed&&_api.equationIndexed))&&
  (_core||(_api.genFence&&_api.deleteFence&&_api.setFence&&_api.testFence));
}
-(void)save:(RNWGLSavedState*)s{
 glGetIntegerv(GL_CURRENT_PROGRAM,&s->program);glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING,&s->drawFBO);glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING,&s->readFBO);
 glGetIntegerv(GL_VERTEX_ARRAY_BINDING,&s->vao);glGetIntegerv(GL_ARRAY_BUFFER_BINDING,&s->arrayBuffer);glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING,&s->unpackBuffer);
 glGetIntegerv(GL_ACTIVE_TEXTURE,&s->activeTexture);glActiveTexture(GL_TEXTURE0);glGetIntegerv(GL_TEXTURE_BINDING_2D,&s->texture0);if(_samplers)glGetIntegerv(GL_SAMPLER_BINDING,&s->sampler0);
 glGetIntegerv(GL_VIEWPORT,s->viewport);glGetIntegerv(GL_POLYGON_MODE,s->polygon);
 if(_indexed){s->blend=_api.isEnabledIndexed(GL_BLEND,0);_api.getBooleanIndexed(GL_COLOR_WRITEMASK,0,s->mask);}else{s->blend=glIsEnabled(GL_BLEND);glGetBooleanv(GL_COLOR_WRITEMASK,s->mask);}
 GLenum factors[]={GL_BLEND_SRC_RGB,GL_BLEND_DST_RGB,GL_BLEND_SRC_ALPHA,GL_BLEND_DST_ALPHA,GL_BLEND_EQUATION_RGB,GL_BLEND_EQUATION_ALPHA};GLint*values[]={&s->blendSrcRGB,&s->blendDstRGB,&s->blendSrcAlpha,&s->blendDstAlpha,&s->blendEquationRGB,&s->blendEquationAlpha};
 for(unsigned i=0;i<6;i++){if(_indexedFactors)_api.getIntegerIndexed(factors[i],0,values[i]);else glGetIntegerv(factors[i],values[i]);}
 for(unsigned i=0;i<RNW_GL_FLAGS;i++){if(!_core&&rnwGLFlags[i]==GL_DEPTH_CLAMP)continue;s->flags[i]=glIsEnabled(rnwGLFlags[i]);}
 if(_srgb)s->srgb=glIsEnabled(GL_FRAMEBUFFER_SRGB);if(!_core)s->alphaTest=glIsEnabled(0x0bc0 /*GL_ALPHA_TEST*/);
 glGetIntegerv(GL_MAX_CLIP_DISTANCES,&s->clipCount);s->clipCount=MAX(0,MIN(8,s->clipCount));for(int i=0;i<s->clipCount;i++)s->clip[i]=glIsEnabled(GL_CLIP_DISTANCE0+i);
}
-(void)restore:(const RNWGLSavedState*)s{
 _api.bindFBO(GL_DRAW_FRAMEBUFFER,s->drawFBO);_api.bindFBO(GL_READ_FRAMEBUFFER,s->readFBO);glUseProgram(s->program);_api.bindVAO(s->vao);glBindBuffer(GL_ARRAY_BUFFER,s->arrayBuffer);glBindBuffer(GL_PIXEL_UNPACK_BUFFER,s->unpackBuffer);
 glActiveTexture(GL_TEXTURE0);glBindTexture(GL_TEXTURE_2D,s->texture0);if(_samplers)glBindSampler(0,s->sampler0);glActiveTexture(s->activeTexture);glViewport(s->viewport[0],s->viewport[1],s->viewport[2],s->viewport[3]);
 if(_core)glPolygonMode(GL_FRONT_AND_BACK,s->polygon[0]);else{glPolygonMode(GL_FRONT,s->polygon[0]);glPolygonMode(GL_BACK,s->polygon[1]);}
 if(_indexed){_api.maskIndexed(0,s->mask[0],s->mask[1],s->mask[2],s->mask[3]);(s->blend?_api.enableIndexed:_api.disableIndexed)(GL_BLEND,0);}else{glColorMask(s->mask[0],s->mask[1],s->mask[2],s->mask[3]);(s->blend?glEnable:glDisable)(GL_BLEND);}
 if(_indexedFactors){_api.blendIndexed(0,s->blendSrcRGB,s->blendDstRGB,s->blendSrcAlpha,s->blendDstAlpha);_api.equationIndexed(0,s->blendEquationRGB,s->blendEquationAlpha);}else{glBlendFuncSeparate(s->blendSrcRGB,s->blendDstRGB,s->blendSrcAlpha,s->blendDstAlpha);glBlendEquationSeparate(s->blendEquationRGB,s->blendEquationAlpha);}
 for(unsigned i=0;i<RNW_GL_FLAGS;i++){if(!_core&&rnwGLFlags[i]==GL_DEPTH_CLAMP)continue;(s->flags[i]?glEnable:glDisable)(rnwGLFlags[i]);}
 if(_srgb)(s->srgb?glEnable:glDisable)(GL_FRAMEBUFFER_SRGB);if(!_core)(s->alphaTest?glEnable:glDisable)(0x0bc0);
 for(int i=0;i<s->clipCount;i++)(s->clip[i]?glEnable:glDisable)(GL_CLIP_DISTANCE0+i);
}
-(void)neutralize:(const RNWGLSavedState*)s{
 for(unsigned i=0;i<RNW_GL_FLAGS;i++){if(!_core&&rnwGLFlags[i]==GL_DEPTH_CLAMP)continue;glDisable(rnwGLFlags[i]);}
 if(_srgb)glDisable(GL_FRAMEBUFFER_SRGB);if(!_core)glDisable(0x0bc0);for(int i=0;i<s->clipCount;i++)glDisable(GL_CLIP_DISTANCE0+i);
 if(_indexed){_api.disableIndexed(GL_BLEND,0);_api.maskIndexed(0,GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);}else{glDisable(GL_BLEND);glColorMask(GL_TRUE,GL_TRUE,GL_TRUE,GL_TRUE);}
 glPolygonMode(GL_FRONT_AND_BACK,GL_FILL);glActiveTexture(GL_TEXTURE0);if(_samplers)glBindSampler(0,0);_api.bindVAO(_vao);glBindBuffer(GL_ARRAY_BUFFER,_vbo);glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);
}
-(GLuint)programFragment:(NSString*)fragment{
 NSString*head=_core?@"#version 150\n":@"#version 120\n";
 NSString*vertex=_core?@"in vec2 p;out vec2 uv;void main(){gl_Position=vec4(p,0,1);uv=(p+1.0)*0.5;}":@"attribute vec2 p;varying vec2 uv;void main(){gl_Position=vec4(p,0,1);uv=(p+1.0)*0.5;}";
 NSString*declarations=_core?@"in vec2 uv;out vec4 color;\n":@"varying vec2 uv;\n";
 fragment=[fragment stringByReplacingOccurrencesOfString:@"SAMPLE"withString:_core?@"texture":@"texture2D"];
 fragment=[fragment stringByReplacingOccurrencesOfString:@"OUTPUT"withString:_core?@"color":@"gl_FragColor"];
 NSString*sources[]={[head stringByAppendingString:vertex],[[head stringByAppendingString:declarations]stringByAppendingString:fragment]};GLuint shaders[2]={0},program=0;BOOL valid=YES;
 for(unsigned i=0;i<2;i++){shaders[i]=glCreateShader(i?GL_FRAGMENT_SHADER:GL_VERTEX_SHADER);const char*text=sources[i].UTF8String;glShaderSource(shaders[i],1,&text,NULL);glCompileShader(shaders[i]);GLint compiled=0;glGetShaderiv(shaders[i],GL_COMPILE_STATUS,&compiled);if(!compiled)valid=NO;}
 if(valid){program=glCreateProgram();glAttachShader(program,shaders[0]);glAttachShader(program,shaders[1]);glBindAttribLocation(program,0,"p");if(_core)glBindFragDataLocation(program,0,"color");glLinkProgram(program);GLint linked=0;glGetProgramiv(program,GL_LINK_STATUS,&linked);if(!linked){glDeleteProgram(program);program=0;}}
 for(unsigned i=0;i<2;i++)if(shaders[i])glDeleteShader(shaders[i]);return program;
}
-(BOOL)texturesWidth:(GLsizei)width height:(GLsizei)height{
 if(_width==width&&_height==height&&_texture[0]&&_texture[1])return YES;
 for(unsigned i=0;i<2;i++){glBindTexture(GL_TEXTURE_2D,_texture[i]);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_BASE_LEVEL,0);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAX_LEVEL,0);glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,width,height,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);_api.bindFBO(GL_DRAW_FRAMEBUFFER,_fbo[i]);_api.attach(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,_texture[i],0);glDrawBuffer(GL_COLOR_ATTACHMENT0);if(_api.status(GL_DRAW_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)return NO;}
 _width=width;_height=height;return YES;
}
-(BOOL)stageWidth:(GLsizei)width height:(GLsizei)height{
 if(_stageWidth==width&&_stageHeight==height&&_stageTexture)return YES;
 glBindTexture(GL_TEXTURE_2D,_stageTexture);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_BASE_LEVEL,0);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAX_LEVEL,0);glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,width,height,0,GL_RGBA,GL_UNSIGNED_BYTE,NULL);_api.bindFBO(GL_DRAW_FRAMEBUFFER,_stageFBO);_api.attach(GL_DRAW_FRAMEBUFFER,GL_COLOR_ATTACHMENT0,GL_TEXTURE_2D,_stageTexture,0);glDrawBuffer(GL_COLOR_ATTACHMENT0);if(_api.status(GL_DRAW_FRAMEBUFFER)!=GL_FRAMEBUFFER_COMPLETE)return NO;
 _stageWidth=width;_stageHeight=height;return YES;
}
-(BOOL)prepare{
 if(_prepared)return YES;if(_failed||CGLGetCurrentContext()!=_context)return NO;
 if(![self loadAPI]){_failed=YES;return NO;}
 RNWGLSavedState saved={0};[self save:&saved];BOOL success=NO;
 /* Sigma4/radius12 Gaussian; adjacent weights are paired for bilinear
  * sampling. Stretching these offsets would introduce holes in the kernel. */
 _programBlur=[self programFragment:@"uniform sampler2D source;uniform vec2 stepUV;void main(){vec4 c=SAMPLE(source,uv)*0.0999083581;c+=(SAMPLE(source,uv+stepUV*1.4765796511)+SAMPLE(source,uv-stepUV*1.4765796511))*0.1850033176;c+=(SAMPLE(source,uv+stepUV*3.4455295350)+SAMPLE(source,uv-stepUV*3.4455295350))*0.1360122676;c+=(SAMPLE(source,uv+stepUV*5.4148988458)+SAMPLE(source,uv-stepUV*5.4148988458))*0.0781768744;c+=(SAMPLE(source,uv+stepUV*7.3849121445)+SAMPLE(source,uv-stepUV*7.3849121445))*0.0351278237;c+=(SAMPLE(source,uv+stepUV*9.3557748935)+SAMPLE(source,uv-stepUV*9.3557748935))*0.0123383268;c+=(SAMPLE(source,uv+stepUV*11.3276683008)+SAMPLE(source,uv-stepUV*11.3276683008))*0.0033872108;OUTPUT=c;}"];
 _programComposite=[self programFragment:@"uniform sampler2D source;uniform float opacity;void main(){vec3 c=SAMPLE(source,uv).rgb;OUTPUT=vec4(c*0.5*opacity,opacity);}"];
 if(_programBlur&&_programComposite){
  _blurSource=glGetUniformLocation(_programBlur,"source");_blurStep=glGetUniformLocation(_programBlur,"stepUV");_compositeSource=glGetUniformLocation(_programComposite,"source");_compositeOpacity=glGetUniformLocation(_programComposite,"opacity");
  _api.genVAO(1,&_vao);_api.bindVAO(_vao);glGenBuffers(1,&_vbo);glBindBuffer(GL_ARRAY_BUFFER,_vbo);const GLfloat vertices[]={-1,-1,3,-1,-1,3};glBufferData(GL_ARRAY_BUFFER,sizeof vertices,vertices,GL_STATIC_DRAW);glEnableVertexAttribArray(0);glVertexAttribPointer(0,2,GL_FLOAT,GL_FALSE,2*sizeof(GLfloat),NULL);
  _api.genFBO(2,_fbo);glGenTextures(2,_texture);_api.genFBO(1,&_stageFBO);glGenTextures(1,&_stageTexture);glActiveTexture(GL_TEXTURE0);glBindBuffer(GL_PIXEL_UNPACK_BUFFER,0);success=[self stageWidth:1 height:1]&&[self texturesWidth:1 height:1];
 }
 [self restore:&saved];_prepared=success;_failed=!success;return success;
}
-(BOOL)encodeWidth:(GLsizei)width height:(GLsizei)height opacity:(float)opacity{
 if(opacity<=0.00001)return YES;
 if(!_prepared||CGLGetCurrentContext()!=_context||!isfinite(opacity)||opacity>1||width<1||height<1||width>8192||height>8192||(uint64_t)width*height>33554432)return NO;
 if(_core&&glIsEnabled(GL_RASTERIZER_DISCARD))return NO;
 if(_transformFeedbackQuery){GLboolean active=GL_FALSE,paused=GL_FALSE;glGetBooleanv(GL_TRANSFORM_FEEDBACK_BUFFER_ACTIVE,&active);glGetBooleanv(GL_TRANSFORM_FEEDBACK_BUFFER_PAUSED,&paused);if(active&&!paused)return NO;}
 RNWGLSavedState saved={0};[self save:&saved];[self neutralize:&saved];BOOL success=NO;
 _api.bindFBO(GL_DRAW_FRAMEBUFFER,0);_api.bindFBO(GL_READ_FRAMEBUFFER,0);GLint read=0,samples=0,maximumDrawBuffers=1;GLenum defaultDraw[16]={0};unsigned drawCount=1;GLboolean doubleBuffered=GL_FALSE,stereo=GL_FALSE;glGetIntegerv(GL_READ_BUFFER,&read);glGetIntegerv(GL_MAX_DRAW_BUFFERS,&maximumDrawBuffers);maximumDrawBuffers=MAX(1,MIN(16,maximumDrawBuffers));for(int i=0;i<maximumDrawBuffers;i++){GLint value=GL_NONE;glGetIntegerv(GL_DRAW_BUFFER0+i,&value);defaultDraw[i]=(GLenum)value;if(value!=GL_NONE)drawCount=(unsigned)i+1;}glGetIntegerv(GL_SAMPLES,&samples);glGetBooleanv(GL_DOUBLEBUFFER,&doubleBuffered);glGetBooleanv(GL_STEREO,&stereo);GLenum buffer=doubleBuffered?GL_BACK:GL_FRONT;
 if(samples<=1&&!stereo){
  double scale=fmin(1,fmin(640.0/width,640.0/height));GLsizei stageWidth=MAX(1,(GLsizei)ceil(width*scale)),stageHeight=MAX(1,(GLsizei)ceil(height*scale));
  GLsizei reducedWidth=MAX(1,(stageWidth+1)/2),reducedHeight=MAX(1,(stageHeight+1)/2);
  if([self stageWidth:stageWidth height:stageHeight]&&[self texturesWidth:reducedWidth height:reducedHeight]){
   _api.bindFBO(GL_READ_FRAMEBUFFER,0);glReadBuffer(buffer);_api.bindFBO(GL_DRAW_FRAMEBUFFER,_stageFBO);_api.blit(0,0,width,height,0,0,stageWidth,stageHeight,GL_COLOR_BUFFER_BIT,GL_LINEAR);
   _api.bindFBO(GL_READ_FRAMEBUFFER,_stageFBO);glReadBuffer(GL_COLOR_ATTACHMENT0);_api.bindFBO(GL_DRAW_FRAMEBUFFER,_fbo[0]);_api.blit(0,0,stageWidth,stageHeight,0,0,reducedWidth,reducedHeight,GL_COLOR_BUFFER_BIT,GL_LINEAR);
   glViewport(0,0,reducedWidth,reducedHeight);glUseProgram(_programBlur);glUniform1i(_blurSource,0);
   _api.bindFBO(GL_DRAW_FRAMEBUFFER,_fbo[1]);glBindTexture(GL_TEXTURE_2D,_texture[0]);glUniform2f(_blurStep,1.0f/reducedWidth,0);glDrawArrays(GL_TRIANGLES,0,3);
   _api.bindFBO(GL_DRAW_FRAMEBUFFER,_fbo[0]);glBindTexture(GL_TEXTURE_2D,_texture[1]);glUniform2f(_blurStep,0,1.0f/reducedHeight);glDrawArrays(GL_TRIANGLES,0,3);
   _api.bindFBO(GL_DRAW_FRAMEBUFFER,0);glDrawBuffer(buffer);glViewport(0,0,width,height);glUseProgram(_programComposite);glUniform1i(_compositeSource,0);glUniform1f(_compositeOpacity,opacity);glBindTexture(GL_TEXTURE_2D,_texture[0]);
   if(_indexed)_api.enableIndexed(GL_BLEND,0);else glEnable(GL_BLEND);
   if(_indexedFactors){_api.blendIndexed(0,GL_ONE,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);_api.equationIndexed(0,GL_FUNC_ADD,GL_FUNC_ADD);}else{glBlendFuncSeparate(GL_ONE,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);}
   glDrawArrays(GL_TRIANGLES,0,3);_encodedFrames++;_sampledPixels+=(uint64_t)reducedWidth*reducedHeight;_stageSampledPixels+=(uint64_t)stageWidth*stageHeight;success=YES;
  }
 }
 _api.bindFBO(GL_DRAW_FRAMEBUFFER,0);if(drawCount>1)glDrawBuffers((GLsizei)drawCount,defaultDraw);else glDrawBuffer(defaultDraw[0]);_api.bindFBO(GL_READ_FRAMEBUFFER,0);glReadBuffer(read);[self restore:&saved];return success;
}
-(BOOL)cursorImage:(NSData*)image x:(double)x y:(double)y canvas:(CGSize)canvas width:(GLsizei)width height:(GLsizei)height{
 if(!image||!RHGCursorImageValid(image.bytes,image.length)||!isfinite(x)||!isfinite(y)||canvas.width<1||canvas.height<1||width<1||height<1||width>8192||height>8192)return NO;
 if(![self prepare]||CGLGetCurrentContext()!=_context||(_core&&glIsEnabled(GL_RASTERIZER_DISCARD)))return NO;
 const RHGCursorImageRequest*q=image.bytes;RNWGLSavedState saved={0};[self save:&saved];[self neutralize:&saved];
 _api.bindFBO(GL_DRAW_FRAMEBUFFER,0);GLint oldDraw=0;glGetIntegerv(GL_DRAW_BUFFER0,&oldDraw);GLboolean doubleBuffered=GL_FALSE;glGetBooleanv(GL_DOUBLEBUFFER,&doubleBuffered);glDrawBuffer(doubleBuffered?GL_BACK:GL_FRONT);
 GLenum stores[]={GL_UNPACK_ALIGNMENT,GL_UNPACK_ROW_LENGTH,GL_UNPACK_SKIP_ROWS,GL_UNPACK_SKIP_PIXELS,GL_UNPACK_SWAP_BYTES,GL_UNPACK_LSB_FIRST};GLint oldStores[6];for(unsigned i=0;i<6;i++){glGetIntegerv(stores[i],&oldStores[i]);glPixelStorei(stores[i],i==0?1:0);}
 if(!_cursorProgram)_cursorProgram=[self programFragment:@"uniform sampler2D source;void main(){OUTPUT=SAMPLE(source,vec2(uv.x,1.0-uv.y));}"];
 if(!_cursorTexture){glGenTextures(1,&_cursorTexture);glBindTexture(GL_TEXTURE_2D,_cursorTexture);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);}else glBindTexture(GL_TEXTURE_2D,_cursorTexture);
 if(_cursorImage!=image){glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,q->width,q->height,0,GL_RGBA,GL_UNSIGNED_BYTE,q->rgba);_cursorImage=image;}
 double sx=width/canvas.width,sy=height/canvas.height,cw=q->logicalWidth*sx,ch=q->logicalHeight*sy;GLint maximum[2];glGetIntegerv(GL_MAX_VIEWPORT_DIMS,maximum);BOOL valid=_cursorProgram&&cw>=1&&ch>=1&&cw<=maximum[0]&&ch<=maximum[1];
 if(valid){glViewport((GLint)lrint(x*width-q->hotX*sx),(GLint)lrint((1-y)*height-(q->logicalHeight-q->hotY)*sy),(GLsizei)lrint(cw),(GLsizei)lrint(ch));glUseProgram(_cursorProgram);glUniform1i(glGetUniformLocation(_cursorProgram,"source"),0);
  if(_indexed){_api.enableIndexed(GL_BLEND,0);if(_indexedFactors){_api.blendIndexed(0,GL_ONE,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);_api.equationIndexed(0,GL_FUNC_ADD,GL_FUNC_ADD);}else{glBlendFuncSeparate(GL_ONE,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);}}
  else{glEnable(GL_BLEND);glBlendFuncSeparate(GL_ONE,GL_ONE_MINUS_SRC_ALPHA,GL_ONE,GL_ONE_MINUS_SRC_ALPHA);glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);}glDrawArrays(GL_TRIANGLES,0,3);
 }
 for(unsigned i=0;i<6;i++)glPixelStorei(stores[i],oldStores[i]);glDrawBuffer((GLenum)oldDraw);[self restore:&saved];return valid;
}
-(BOOL)drawHUDWithPixels:(const uint8_t*)pixels width:(GLsizei)hudW height:(GLsizei)hudH screenWidth:(GLsizei)width screenHeight:(GLsizei)height{
 if(!pixels||hudW<1||hudH<1||width<1||height<1||width>8192||height>8192)return NO;
 if(![self prepare]||CGLGetCurrentContext()!=_context||(_core&&glIsEnabled(GL_RASTERIZER_DISCARD)))return NO;
 RNWGLSavedState saved={0};[self save:&saved];[self neutralize:&saved];
 _api.bindFBO(GL_DRAW_FRAMEBUFFER,0);
 GLint oldDraw=0;glGetIntegerv(GL_DRAW_BUFFER0,&oldDraw);GLboolean doubleBuffered=GL_FALSE;glGetBooleanv(GL_DOUBLEBUFFER,&doubleBuffered);glDrawBuffer(doubleBuffered?GL_BACK:GL_FRONT);
 GLenum stores[]={GL_UNPACK_ALIGNMENT,GL_UNPACK_ROW_LENGTH,GL_UNPACK_SKIP_ROWS,GL_UNPACK_SKIP_PIXELS,GL_UNPACK_SWAP_BYTES,GL_UNPACK_LSB_FIRST};GLint oldStores[6];for(unsigned i=0;i<6;i++){glGetIntegerv(stores[i],&oldStores[i]);glPixelStorei(stores[i],i==0?1:0);}
 if(!_hudProgram)_hudProgram=[self programFragment:@"uniform sampler2D source;void main(){OUTPUT=SAMPLE(source,vec2(uv.x,1.0-uv.y));}"];
 if(!_hudTexture){
  glGenTextures(1,&_hudTexture);glBindTexture(GL_TEXTURE_2D,_hudTexture);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_NEAREST);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_S,GL_CLAMP_TO_EDGE);glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA8,hudW,hudH,0,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
 }else{
  glBindTexture(GL_TEXTURE_2D,_hudTexture);
  glTexSubImage2D(GL_TEXTURE_2D,0,0,0,hudW,hudH,GL_RGBA,GL_UNSIGNED_BYTE,pixels);
 }
 GLint maximum[2]={0};glGetIntegerv(GL_MAX_VIEWPORT_DIMS,maximum);
 int scale=(width>=1440||height>=900)?2:1;
 GLsizei drawW=hudW*scale,drawH=hudH*scale;
 GLint vx=16, vy=height-drawH-16;if(vy<0)vy=0;
 BOOL valid=_hudProgram&&drawW<=maximum[0]&&drawH<=maximum[1];
 if(valid){
  glViewport(vx,vy,drawW,drawH);glUseProgram(_hudProgram);glUniform1i(glGetUniformLocation(_hudProgram,"source"),0);
  if(_indexed){_api.enableIndexed(GL_BLEND,0);if(_indexedFactors){_api.blendIndexed(0,GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);_api.equationIndexed(0,GL_FUNC_ADD,GL_FUNC_ADD);}else{glBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);}}
  else{glEnable(GL_BLEND);glBlendFuncSeparate(GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA,GL_SRC_ALPHA,GL_ONE_MINUS_SRC_ALPHA);glBlendEquationSeparate(GL_FUNC_ADD,GL_FUNC_ADD);}
  glDrawArrays(GL_TRIANGLES,0,3);
 }
 for(unsigned i=0;i<6;i++)glPixelStorei(stores[i],oldStores[i]);glDrawBuffer((GLenum)oldDraw);[self restore:&saved];return valid;
}
-(void)clearCompletion{
 if(CGLGetCurrentContext()!=_context)return;
 if(_fence){glDeleteSync(_fence);_fence=NULL;}if(_appleFence){_api.deleteFence(1,&_appleFence);_appleFence=0;}
}
-(void)beginCompletion{
 [self clearCompletion];if(_core)_fence=glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0);else{_api.genFence(1,&_appleFence);_api.setFence(_appleFence);}
}
-(int)completion{
 if(CGLGetCurrentContext()!=_context)return -1;
 if(_core){if(!_fence)return -1;GLenum value=glClientWaitSync(_fence,0,0);return value==GL_ALREADY_SIGNALED||value==GL_CONDITION_SATISFIED?1:value==GL_TIMEOUT_EXPIRED?0:-1;}
 return _appleFence?(_api.testFence(_appleFence)?1:0):-1;
}
@end
