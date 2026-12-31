/* SPDX-License-Identifier: LGPL-2.1-or-later */
#ifndef READY_HOSTED_MOUSE_MOTION_H
#define READY_HOSTED_MOUSE_MOTION_H
#include <stdbool.h>
#include <math.h>
typedef struct {bool relative;int x,y;} RWHMouseMotion;
/* A clipped virtual cursor and an unbounded raw delta are separate domains.
 * Never change raw packet kind merely because the virtual point hit a clip. */
static inline RWHMouseMotion rwh_mouse_motion(bool relative,double pointX,double pointY,
        double dx,double dy,double scale,double*remainderX,double*remainderY){
 if(!relative){*remainderX=*remainderY=0;return(RWHMouseMotion){false,(int)floor(pointX),(int)floor(pointY)};}
 *remainderX+=dx;*remainderY+=dy;
 int x=(int)(*remainderX*scale),y=(int)(*remainderY*scale);
 *remainderX-=x/scale;*remainderY-=y/scale;return(RWHMouseMotion){true,x,y};
}
#endif
