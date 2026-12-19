#include "mpk_pdf.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
static double now(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
int main(int argc,char**argv){
  mpk_pdf*d=NULL; int rc=mpk_pdf_open(&d,argv[1]);
  if(rc){printf("open rc=%d\n",rc);return 1;}
  int n=mpk_pdf_page_count(d); printf("pages=%d size=%.1f MB\n",n,(double)mpk_pdf_size(d)/1e6);
  int ok=0; double t0=now();
  for(int i=0;i<n && i<(argc>2?atoi(argv[2]):n);i++){
    mpk_page pi; mpk_pdf_page(d,i,&pi);
    if(pi.full_image) ok++;
    if(i<5||i==n-1) printf("p%-4d %.0fx%.0fpt img %dx%d full=%d %s\n",i,pi.w_pt,pi.h_pt,pi.img_w,pi.img_h,pi.full_image,pi.why);
  }
  printf("full_image=%d/%d  %s\n",ok,n,rc?"":"");
  if(argc>3){
    mpk_img im; char err[128]; double t1=now();
    rc=mpk_pdf_page_image(d,argc>4?atoi(argv[4]):0,&im,err,sizeof err);
    printf("extract p0 rc=%d %dx%d %.1fms %s\n",rc,im.w,im.h,(now()-t1)*1000,err);
    if(rc==0){FILE*f=fopen(argv[3],"wb");fwrite(im.pix,1,(size_t)im.w*im.h*3,f);fclose(f);mpk_img_free(&im);}
  }
  printf("page-scan %.1fs\n",now()-t0);
  mpk_pdf_close(d); return 0;
}
