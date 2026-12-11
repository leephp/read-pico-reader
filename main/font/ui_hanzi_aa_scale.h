/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：正文补字按原始墨量校正放大灰边，独立于UI的旧位图缩放。
 * English: Reader supplements calibrate enlarged edges to source ink, separate from legacy UI scaling.
 */
#pragma once
#include "ui_hanzi.h"
// 用户2026-11-12：S31 调试页可微调补字灰边与墨量，值只在调试期改变，固化前不写默认。
// User2026-11-12: the S31 debug page tunes supplement AA edges/ink; values are debug-time only
// until the chosen numbers are baked into the defaults.
static inline int hanzi_floor(int n,int d){return n>=0?n/d:-((-n+d-1)/d);}
static inline void ui_hanzi_aa_bounds(const uint8_t*r,int px,int*x0,int*y0,int*x1,int*y1){
 *x0=hanzi_floor((int8_t)r[0]*px,24);*y0=hanzi_floor((int8_t)r[1]*px,24);
 *x1=-hanzi_floor(-((int8_t)r[0]+r[2])*px,24);*y1=-hanzi_floor(-((int8_t)r[1]+r[3])*px,24);
}
static inline unsigned hanzi_aa_sample(const uint8_t*r,int x,int y){
 if(x<0||y<0||x>=r[2]||y>=r[3])return 0;
 unsigned p=(unsigned)y*24+x;return ((r[5+p/2]>>((p%2)*4))&15)*17;
}
static inline void hanzi_cubic_weights(unsigned fraction,float w[4]){
 float t=fraction/256.f,t2=t*t,t3=t2*t;
 w[0]=-.5f*t+t2-.5f*t3;w[1]=1-2.5f*t2+1.5f*t3;
 w[2]=.5f*t+2*t2-1.5f*t3;w[3]=-.5f*t2+.5f*t3;
}
static inline uint8_t ui_hanzi_aa_sample_scaled(const uint8_t*r,int px,int x,int y){
 if(px<8||px>160)return 0;
 int ox=(int8_t)r[0],oy=(int8_t)r[1];
 if(px<24){
  int l=hanzi_floor(x*24*256,px)-ox*256,t=hanzi_floor(y*24*256,px)-oy*256;
  int right=hanzi_floor((x+1)*24*256,px)-ox*256,bottom=hanzi_floor((y+1)*24*256,px)-oy*256;
  unsigned total=(unsigned)(right-l)*(unsigned)(bottom-t),sum=0;
  for(int sy=hanzi_floor(t,256);sy*256<bottom;++sy)for(int sx=hanzi_floor(l,256);sx*256<right;++sx){
   int a=l>sx*256?l:sx*256,b=right<(sx+1)*256?right:(sx+1)*256;
   int c=t>sy*256?t:sy*256,d=bottom<(sy+1)*256?bottom:(sy+1)*256;
   sum+=hanzi_aa_sample(r,sx,sy)*(unsigned)(b-a)*(unsigned)(d-c);
  }
  return total?(uint8_t)((sum+total/2)/total):0;
 }
 int sx=hanzi_floor((2*x+1)*24*256,2*px)-ox*256-128,sy=hanzi_floor((2*y+1)*24*256,2*px)-oy*256-128;
 int ix=hanzi_floor(sx,256),iy=hanzi_floor(sy,256);unsigned fx=sx-ix*256,fy=sy-iy*256;
 if(px==24)return (uint8_t)hanzi_aa_sample(r,ix,iy);
 // 四点插值减少低分辨率灰边向笔画间隙扩散。/ Four-tap interpolation limits gray-edge spread into stroke gaps.
 float wx[4],wy[4],sum=0;hanzi_cubic_weights(fx,wx);hanzi_cubic_weights(fy,wy);
 for(int yy=0;yy<4;++yy)for(int xx=0;xx<4;++xx)sum+=hanzi_aa_sample(r,ix+xx-1,iy+yy-1)*wx[xx]*wy[yy];
 int coverage=(int)(sum+.5f);
 return (uint8_t)(coverage<0?0:coverage>255?255:coverage);
}
static inline uint8_t hanzi_aa_edge(unsigned alpha,int px,int center){
 if(!alpha)return 0;
 int a=128+((int)alpha*256-center)*px/(24*256);
 return (uint8_t)(a<0?0:a>255?255:a);
}
static inline void ui_hanzi_aa_raster(const uint8_t*r,int px,int x0,int y0,
                                    int width,int height,uint8_t*out,const uint8_t cover[256]){
 uint16_t histogram[256]={0};
 if(px>24&&px<=160&&width>0&&height>0&&r[2]<=24&&r[3]<=24){
  // 预解包 24×24 源字形并将行列四点插值拆分为可分离两遍，避免逐像素重复算三次权重与除法。
  // Unpack the 24x24 source once and separate the 4-tap cubic filter by row/column to avoid per-pixel weight/division recomputation.
  const int ox=(int8_t)r[0],oy=(int8_t)r[1],sw=r[2],sh=r[3];
  uint32_t area=0,edge=0;
  {
   uint8_t src[24*24];
   for(int sy=0;sy<sh;++sy){
    for(int sx=0;sx<sw;++sx){
     unsigned a=hanzi_aa_sample(r,sx,sy);
     src[sy*24+sx]=(uint8_t)a;
     area+=a;edge+=cover[a];
    }
   }
   enum { AA_TILE = 48 };
   int16_t ix_tile[AA_TILE];
   float wx_tile[AA_TILE][4];
   float row_s[24];
   for(int x_base=0;x_base<width;x_base+=AA_TILE){
    int tile_w=width-x_base;
    if(tile_w>AA_TILE)tile_w=AA_TILE;
    for(int tx=0;tx<tile_w;++tx){
     int sx=hanzi_floor((2*(x0+x_base+tx)+1)*24*256,2*px)-ox*256-128;
     int ix=hanzi_floor(sx,256);
     ix_tile[tx]=(int16_t)ix;
     hanzi_cubic_weights((unsigned)(sx-ix*256),wx_tile[tx]);
    }
    for(int y=0;y<height;++y){
     int sy=hanzi_floor((2*(y0+y)+1)*24*256,2*px)-oy*256-128;
     int iy=hanzi_floor(sy,256);
     float wy[4];
     hanzi_cubic_weights((unsigned)(sy-iy*256),wy);
     for(int sx=0;sx<sw;++sx){
      float v=0.f;
      for(int yy=0;yy<4;++yy){
       int ry=iy+yy-1;
       if((unsigned)ry<(unsigned)sh)v+=(float)src[ry*24+sx]*wy[yy];
      }
      row_s[sx]=v;
     }
     uint8_t *dst=out+(size_t)y*width+x_base;
     for(int tx=0;tx<tile_w;++tx){
      float sum=0.f;
      int bx=(int)ix_tile[tx]-1;
      for(int xx=0;xx<4;++xx){
       int rx=bx+xx;
       if((unsigned)rx<(unsigned)sw)sum+=row_s[rx]*wx_tile[tx][xx];
      }
      int coverage=(int)(sum+.5f);
      uint8_t a=(uint8_t)(coverage<0?0:coverage>255?255:coverage);
      dst[tx]=a;++histogram[a];
     }
    }
   }
  }
  // 面积随字号平方变化，灰边的附加墨量随周长变化；避免将密集字一律加粗。
  // Area scales quadratically and extra AA ink with perimeter, avoiding blanket thickening of dense glyphs.
  uint64_t total=(uint64_t)area*px*px;
  if(edge>=area)total+=(uint64_t)(edge-area)*px*24;
  else total-=(uint64_t)(area-edge)*px*24;
  uint32_t target=(uint32_t)((total+288)/576);
  uint8_t nz_a[255];
  uint16_t nz_c[255];
  unsigned nz_n=0;
  for(unsigned a=1;a<256;++a)if(histogram[a]){nz_a[nz_n]=(uint8_t)a;nz_c[nz_n]=histogram[a];++nz_n;}
  int low=0,high=255*256;
  for(int pass=0;pass<16&&low<high;++pass){
   int center=(low+high)/2;uint32_t ink=0;
   for(unsigned i=0;i<nz_n;++i)ink+=(uint32_t)nz_c[i]*cover[hanzi_aa_edge(nz_a[i],px,center)];
   if(ink>target)low=center+1;else high=center;
  }
  int center=(low+high)/2;
  uint8_t lut[256];
  for(unsigned a=0;a<256;++a)lut[a]=hanzi_aa_edge(a,px,center);
  for(int i=0;i<width*height;++i)out[i]=lut[out[i]];
  return;
 }
 for(int y=0;y<height;++y)for(int x=0;x<width;++x){
  uint8_t a=ui_hanzi_aa_sample_scaled(r,px,x0+x,y0+y);out[y*width+x]=a;++histogram[a];
 }
 if(px<=24)return;
 uint32_t area=0,edge=0;
 for(int y=0;y<r[3];++y)for(int x=0;x<r[2];++x){
  unsigned a=hanzi_aa_sample(r,x,y);area+=a;edge+=cover[a];
 }
 uint64_t total=(uint64_t)area*px*px;
 if(edge>=area)total+=(uint64_t)(edge-area)*px*24;
 else total-=(uint64_t)(area-edge)*px*24;
 uint32_t target=(uint32_t)((total+288)/576);
 int low=0,high=255*256;
 for(int pass=0;pass<16&&low<high;++pass){
  int center=(low+high)/2;uint32_t ink=0;
  for(unsigned a=1;a<256;++a)if(histogram[a])ink+=(uint32_t)histogram[a]*cover[hanzi_aa_edge(a,px,center)];
  if(ink>target)low=center+1;else high=center;
 }
 int center=(low+high)/2;
 uint8_t lut[256];
 for(unsigned a=0;a<256;++a)lut[a]=hanzi_aa_edge(a,px,center);
 for(int i=0;i<width*height;++i)out[i]=lut[out[i]];
}
