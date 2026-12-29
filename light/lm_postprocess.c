#include "light.h"
#include "lightdata.h"
#include <omp.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef min
#define min(a,b) ((a) < (b) ? (a) : (b))
#endif
#ifndef max
#define max(a,b) ((a) > (b) ? (a) : (b))
#endif
#ifndef clamp
#define clamp(v, a, b) min(max(v, a), b)
#endif

#define AA_ANGLE_MATCH_COS 0.85f

/* Maximum angle deviation (in degrees) to consider two adjacent planar surfaces as partners for lightmap smoothing */
#define COPLANAR_TOLERANCE_DEGREES 8.0f // 10.0f

static int lightmapAA;
static float lightmapSmoothRadius;
static int lightmapSmoothPasses;

#define FILTER_UPSCALE 1
#define TRISOUP_SMOOTH_CHEAT(A) ((A) + (useOpenCL ? 1.0f : 1.5f))

typedef struct {
    int *surfIndices;
    int numSurfaces;
    float maxRadius;
} trisoupGroup_t;

typedef struct { vec3_t pos; vec3_t normal; qboolean valid; } pixelCache_t;

typedef struct {
	int surfaceNum; vec3_t origin; vec3_t vecs[2]; float invMagSq[2]; int width, height; int lmNum; int lmOffset[2];
	vec3_t normal; float dist; int surfaceFlags; int contentFlags; int numPartners; int *partners;
	float smoothingRadius;
} planarInfo_t;

static planarInfo_t *planarSurfaces = NULL;
static int numPlanarSurfaces = 0;
static int *planarSortIndex = NULL;

typedef struct aaTexel_s { vec3_t pos; vec3_t normal; vec3_t color; vec3_t dir; vec3_t nrm; float density; struct aaTexel_s *next; } aaTexel_t;

#define POS_TO_INT(p) ((int)roundf((p) * 128.0f))
typedef struct { int v[2][3]; } edge_t;
typedef struct { edge_t edge; int surfaceIdx; } edgeRef_t;

static int ComparePlanarInfo(const void *a, const void *b) {
	const planarInfo_t *pa = &planarSurfaces[*(const int *)a], *pb = &planarSurfaces[*(const int *)b];
	for (int i=0; i<3; i++) {
		if (pa->normal[i] < pb->normal[i]-0.0001f) return -1;
		if (pa->normal[i] > pb->normal[i]+0.0001f) return 1;
	}
	if (pa->dist < pb->dist-0.01f) return -1;
	if (pa->dist > pb->dist+0.01f) return 1;
	return 0;
}

static int CompareEdges(const void *a, const void *b) {
	const edgeRef_t *ea = (const edgeRef_t *)a, *eb = (const edgeRef_t *)b;
	for (int i=0; i<2; i++) {
		for (int j=0; j<3; j++) {
			if (ea->edge.v[i][j] < eb->edge.v[i][j]) return -1;
			if (ea->edge.v[i][j] > eb->edge.v[i][j]) return 1;
		}
	}
	return 0;
}

void BuildPlanarSurfaceIndex(void) {
	int i, j, k;
	if (planarSurfaces) {
		for (i=0; i<numPlanarSurfaces; i++) {
			if (planarSurfaces[i].partners) Q_Free(planarSurfaces[i].partners);
		}
		Q_Free(planarSurfaces);
	}
	if (planarSortIndex) Q_Free(planarSortIndex);
	numPlanarSurfaces = 0;
	planarSurfaces = Q_Alloc(numDrawSurfaces * sizeof(planarInfo_t));
	planarSortIndex = Q_Alloc(numDrawSurfaces * sizeof(int));
	for (i=0; i<numDrawSurfaces; i++) {
		dsurface_t *ds = &drawSurfaces[i];
		if (ds->lightmapNum[0] < 0) continue;
		if (ds->surfaceType != MST_PLANAR && ds->surfaceType != MST_PATCH) continue;
		planarInfo_t *p = &planarSurfaces[numPlanarSurfaces];
		planarSortIndex[numPlanarSurfaces] = numPlanarSurfaces;
		numPlanarSurfaces++;
		p->surfaceNum = i;
		VectorCopy(ds->lightmapOrigin, p->origin);
		if (ds->surfaceType == MST_PLANAR) {
			VectorMA(p->origin, -0.5f, ds->lightmapVecs[0], p->origin);
			VectorMA(p->origin, -0.5f, ds->lightmapVecs[1], p->origin);
			VectorCopy(ds->lightmapVecs[0], p->vecs[0]);
			VectorCopy(ds->lightmapVecs[1], p->vecs[1]);
		} else {
			mesh_t *m = localSurfaces[i].patchMesh;
			if (m && m->width>1 && m->height>1) {
				vec3_t vU, vV;
				VectorSubtract(m->verts[1].xyz, m->verts[0].xyz, vU);
				VectorSubtract(m->verts[m->width].xyz, m->verts[0].xyz, vV);
				VectorMA(p->origin, -0.5f, vU, p->origin);
				VectorMA(p->origin, -0.5f, vV, p->origin);
				VectorCopy(vU, p->vecs[0]);
				VectorCopy(vV, p->vecs[1]);
			} else {
				VectorClear(p->vecs[0]);
				VectorClear(p->vecs[1]);
			}
		}
		VectorAdd(p->origin, localSurfaces[i].entityOrigin, p->origin);
		p->invMagSq[0] = (DotProduct(p->vecs[0], p->vecs[0]) > 0.0001f) ? 1.0f / DotProduct(p->vecs[0], p->vecs[0]) : 0;
		p->invMagSq[1] = (DotProduct(p->vecs[1], p->vecs[1]) > 0.0001f) ? 1.0f / DotProduct(p->vecs[1], p->vecs[1]) : 0;
		p->width = ds->lightmapWidth;
		p->height = ds->lightmapHeight;
		p->lmNum = ds->lightmapNum[0];
		p->lmOffset[0] = ds->lightmapOffset[0][0];
		p->lmOffset[1] = ds->lightmapOffset[0][1];
		CrossProduct(p->vecs[0], p->vecs[1], p->normal);
		VectorNormalize(p->normal, p->normal);
		p->dist = DotProduct(p->origin, p->normal);
		p->surfaceFlags = dshaders[ds->shaderNum].surfaceFlags;
		p->contentFlags = dshaders[ds->shaderNum].contentFlags;
		p->smoothingRadius = localSurfaces[i].smoothingRadius;
		p->numPartners = 0;
		p->partners = NULL;
	}
	if (numPlanarSurfaces == 0) return;
	edgeRef_t *allEdges = Q_Alloc(numDrawIndexes * sizeof(edgeRef_t));
	int numEdges = 0;
	for (i=0; i<numPlanarSurfaces; i++) {
		dsurface_t *ds = &drawSurfaces[planarSurfaces[i].surfaceNum];
		for (j=0; j<ds->numIndexes; j+=3) {
			for (k=0; k<3; k++) {
				int idx1 = ds->firstVert+drawIndexes[ds->firstIndex+j+k];
				int idx2 = ds->firstVert+drawIndexes[ds->firstIndex+j+((k+1)%3)];
				vec3_t p1, p2;
				VectorCopy(drawVerts[idx1].xyz, p1);
				VectorCopy(drawVerts[idx2].xyz, p2);
				int ip1[3] = {POS_TO_INT(p1[0]), POS_TO_INT(p1[1]), POS_TO_INT(p1[2])};
				int ip2[3] = {POS_TO_INT(p2[0]), POS_TO_INT(p2[1]), POS_TO_INT(p2[2])};
				edgeRef_t *e = &allEdges[numEdges++];
				e->surfaceIdx = i;
				if (ip1[0]>ip2[0] || (ip1[0]==ip2[0]&&ip1[1]>ip2[1]) || (ip1[0]==ip2[0]&&ip1[1]==ip2[1]&&ip1[2]>ip2[2])) {
					for(int m=0; m<3; m++) {
						e->edge.v[0][m]=ip2[m];
						e->edge.v[1][m]=ip1[m];
					}
				} else {
					for(int m=0; m<3; m++) {
						e->edge.v[0][m]=ip1[m];
						e->edge.v[1][m]=ip2[m];
					}
				}
			}
		}
	}
	qsort(allEdges, numEdges, sizeof(edgeRef_t), CompareEdges);
	for (i=0; i<numEdges; ) {
		int next = i+1;
		while (next < numEdges && CompareEdges(&allEdges[i], &allEdges[next]) == 0) next++;
		if (next > i+1) {
			for (j=i; j<next; j++) {
				for (k=j+1; k<next; k++) {
					int s1=allEdges[j].surfaceIdx, s2=allEdges[k].surfaceIdx;
					if (s1==s2) continue;
					planarInfo_t *p1=&planarSurfaces[s1], *p2=&planarSurfaces[s2];
                    dsurface_t *ds1 = &drawSurfaces[p1->surfaceNum];
                    dsurface_t *ds2 = &drawSurfaces[p2->surfaceNum];
                    // Never link an original surface with its doubleside reverse copy
                    // (the patch path below bypasses the planar normal rejection).
                    if (localSurfaces[p1->surfaceNum].doublesideBack !=
                        localSurfaces[p2->surfaceNum].doublesideBack)
                    {
                        continue;
                    }
                    if (ds1->surfaceType != MST_PATCH && ds2->surfaceType != MST_PATCH) {
                        float coplanarCos = cos(COPLANAR_TOLERANCE_DEGREES * Q_PI / 180.0f);
                        float dot = DotProduct(p1->normal, p2->normal);
                        
                        if (dot < coplanarCos) {
                            continue;
                        }

                        /* The distance-to-origin check is only mathematically valid for perfectly parallel planes.
                           Even a 1-degree angle difference at 1000 units from the origin will cause a huge 
                           divergence in mathematical distance, causing false-rejections. 
                           Therefore, we only distance-check surfaces that are essentially parallel (> 0.999f). */
                        if (dot > 0.999f && fabs(p1->dist - p2->dist) > 0.1f) continue;
                    }
					qboolean f=qfalse;
					for(int m=0; m<p1->numPartners; m++) {
						if(p1->partners[m]==s2) {
							f=qtrue;
							break;
						}
					}
					if(!f) {
						p1->partners=realloc(p1->partners, (p1->numPartners+1)*sizeof(int));
						p1->partners[p1->numPartners++]=s2;
					}
					f=qfalse;
					for(int m=0; m<p2->numPartners; m++) {
						if(p2->partners[m]==s1) {
							f=qtrue;
							break;
						}
					}
					if(!f) {
						p2->partners=realloc(p2->partners, (p2->numPartners+1)*sizeof(int));
						p2->partners[p2->numPartners++]=s1;
					}
				}
			}
		}
		i=next;
	}
	Q_Free(allEdges);
	qsort(planarSortIndex, numPlanarSurfaces, sizeof(int), ComparePlanarInfo);
}

void FreePlanarSurfaceIndex(void) {
	if (planarSurfaces) {
		for (int i=0; i<numPlanarSurfaces; i++) {
			if (planarSurfaces[i].partners) Q_Free(planarSurfaces[i].partners);
		}
		Q_Free(planarSurfaces);
	}
	if (planarSortIndex) Q_Free(planarSortIndex);
	planarSurfaces=NULL;
	planarSortIndex=NULL;
	numPlanarSurfaces=0;
}

qboolean SampleLightmapWorldBilinear(int srcIdx, const vec3_t pos, const vec3_t normal, float *out, const float *buf) {
	if (srcIdx<0 || srcIdx>=numPlanarSurfaces) return qfalse;
	planarInfo_t *srcP = &planarSurfaces[srcIdx];
	for (int i=0; i<srcP->numPartners; i++) {
		planarInfo_t *p = &planarSurfaces[srcP->partners[i]]; vec3_t d; VectorSubtract(pos, p->origin, d);
		float u = DotProduct(d, p->vecs[0])*p->invMagSq[0], v = DotProduct(d, p->vecs[1])*p->invMagSq[1];
		if (u<-0.51f || u>(float)p->width-0.49f || v<-0.51f || v>(float)p->height-0.49f) continue;
		float ux=u-0.5f, vy=v-0.5f; int x0=(int)floorf(ux), y0=(int)floorf(vy); float fx=ux-x0, fy=vy-y0;
		int x1=x0+1, y1=y0+1; x0=max(0,min(p->width-1,x0)); x1=max(0,min(p->width-1,x1)); y0=max(0,min(p->height-1,y0)); y1=max(0,min(p->height-1,y1));
		int p00=(p->lmNum*LIGHTMAP_HEIGHT+p->lmOffset[1]+y0)*LIGHTMAP_WIDTH+p->lmOffset[0]+x0;
		int p10=(p->lmNum*LIGHTMAP_HEIGHT+p->lmOffset[1]+y0)*LIGHTMAP_WIDTH+p->lmOffset[0]+x1;
		int p01=(p->lmNum*LIGHTMAP_HEIGHT+p->lmOffset[1]+y1)*LIGHTMAP_WIDTH+p->lmOffset[0]+x0;
		int p11=(p->lmNum*LIGHTMAP_HEIGHT+p->lmOffset[1]+y1)*LIGHTMAP_WIDTH+p->lmOffset[0]+x1;
		float w00=(1-fx)*(1-fy), w10=fx*(1-fy), w01=(1-fx)*fy, w11=fx*fy;
		if (lightAlphaMask[p00]==0) w00=0; 
		if (lightAlphaMask[p10]==0) w10=0; 
		if (lightAlphaMask[p01]==0) w01=0; 
		if (lightAlphaMask[p11]==0) w11=0;
		float sW = w00+w10+w01+w11;
		if (sW>0.01f) {
			for(int c=0; c<3; c++) {
				out[c]=(w00*buf[p00*3+c]+w10*buf[p10*3+c]+w01*buf[p01*3+c]+w11*buf[p11*3+c])/sW;
			}
			return qtrue;
		}
	}
	return qfalse;
}


static qboolean GetFilteredTexel(int sIdx, float px, float py, float *out, const float *buf) {
	planarInfo_t *pI = &planarSurfaces[sIdx]; dsurface_t *ds = &drawSurfaces[pI->surfaceNum];
	float ux=px-0.5f, vy=py-0.5f; int x0=(int)floorf(ux), y0=(int)floorf(vy); float fx=ux-x0, fy=vy-y0;
	if (x0>=0 && x0+1<ds->lightmapWidth && y0>=0 && y0+1<ds->lightmapHeight) {
		int x1=x0+1, y1=y0+1, base=(ds->lightmapNum[0]*LIGHTMAP_HEIGHT+ds->lightmapOffset[0][1])*LIGHTMAP_WIDTH+ds->lightmapOffset[0][0];
		int p00=base+y0*LIGHTMAP_WIDTH+x0, p10=base+y0*LIGHTMAP_WIDTH+x1, p01=base+y1*LIGHTMAP_WIDTH+x0, p11=base+y1*LIGHTMAP_WIDTH+x1;
		float w00=(1-fx)*(1-fy), w10=fx*(1-fy), w01=(1-fx)*fy, w11=fx*fy;
		if (lightAlphaMask[p00]==0) w00=0; 
		if (lightAlphaMask[p10]==0) w10=0; 
		if (lightAlphaMask[p01]==0) w01=0; 
		if (lightAlphaMask[p11]==0) w11=0;
		float sW = w00+w10+w01+w11;
		if (sW>0.01f) {
			for(int c=0; c<3; c++) {
				out[c]=(w00*buf[p00*3+c]+w10*buf[p10*3+c]+w01*buf[p01*3+c]+w11*buf[p11*3+c])/sW;
			}
			return qtrue;
		}
	}
	vec3_t wP; VectorMA(pI->origin, px, pI->vecs[0], wP); VectorMA(wP, py, pI->vecs[1], wP);
	if (SampleLightmapWorldBilinear(sIdx, wP, ds->lightmapVecs[2], out, buf)) return qtrue;
	int cx=max(0,min(ds->lightmapWidth-1,x0)), cy=max(0,min(ds->lightmapHeight-1,y0));
	int p = (ds->lightmapNum[0]*LIGHTMAP_HEIGHT+ds->lightmapOffset[0][1]+cy)*LIGHTMAP_WIDTH+ds->lightmapOffset[0][0]+cx;
	if (lightAlphaMask[p]==0) return qfalse;
	VectorCopy(&buf[p*3], out);
	return qtrue;
}

static const float ssPattern8[][2] = { {0,0}, {-0.354f,-0.854f}, {0.354f,-0.354f}, {0.854f,0.146f}, {0.354f,0.646f}, {-0.146f,0.354f}, {-0.646f,-0.146f}, {-0.854f,0.354f} };

void GpuLightmapState_Upload(void) {
    int s, x, y;
    GpuLightmapState *st = &g_gpuLM;
    cl_int err;
    int scale = upscale ? 2 : 1;
    st->upscale = scale;
    int totalP1x = numLightBytes/3, totalP = totalP1x*scale*scale;
    st->totalAtlasPixels=totalP;
    st->numPlanarSurfaces=numPlanarSurfaces;
    st->pingIsA=1;
    size_t aB = (size_t)totalP*3*sizeof(float), mB = (size_t)totalP*sizeof(byte);
    float *tA = lightFloats;
    byte *tM = lightAlphaMask;
    if (scale > 1) {
        if (verbose) _printf("  Upscaling atlas to 2x...\n");
        tA = Q_Alloc(aB);
        tM = Q_Alloc(mB);
        int nL=totalP1x/(LIGHTMAP_WIDTH*LIGHTMAP_HEIGHT), W=LIGHTMAP_WIDTH, H=LIGHTMAP_HEIGHT, Ws=W*scale, Hs=H*scale;
        #pragma omp parallel for schedule(static)
        for (int m=0; m<nL; m++) {
            for (int ys=0; ys<Hs; ys++) {
                for (int xs=0; xs<Ws; xs++) {
                    int ps=(m*Hs+ys)*Ws+xs;
                    float fx=((float)xs+0.5f)/scale-0.5f, fy=((float)ys+0.5f)/scale-0.5f;
                    int ix0=(int)floorf(fx), iy0=(int)floorf(fy);
                    float tx=fx-ix0, ty=fy-iy0;
                    int ix1=max(0,min(W-1,ix0+1)), iy1=max(0,min(H-1,iy0+1));
                    ix0=max(0,min(W-1,ix0));
                    iy0=max(0,min(H-1,iy0));
                    int i00=(m*H+iy0)*W+ix0, i10=(m*H+iy0)*W+ix1, i01=(m*H+iy1)*W+ix0, i11=(m*H+iy1)*W+ix1;
                    float w00=(1-tx)*(1-ty), w10=tx*(1-ty), w01=(1-tx)*ty, w11=tx*ty;
                    if (lightAlphaMask[i00]==0) w00=0;
                    if (lightAlphaMask[i10]==0) w10=0;
                    if (lightAlphaMask[i01]==0) w01=0;
                    if (lightAlphaMask[i11]==0) w11=0;
                    float *dst=&tA[ps*3], sW=w00+w10+w01+w11;
                    if (sW>0.01f) {
                        float iW=1.0f/sW;
                        for(int c=0;c<3;c++) dst[c]=(w00*lightFloats[i00*3+c]+w10*lightFloats[i10*3+c]+w01*lightFloats[i01*3+c]+w11*lightFloats[i11*3+c])*iW;
                    } else {
                        int in=(lightAlphaMask[i00]!=0)?i00:(lightAlphaMask[i10]!=0?i10:(lightAlphaMask[i01]!=0?i01:i11));
                        VectorCopy(&lightFloats[in*3], dst);
                    }
                    tM[ps] = lightAlphaMask[(m*H+(ys/scale))*W+(xs/scale)];
                }
            }
        }
        #pragma omp parallel for schedule(dynamic, 1)
        for (int sidx=0; sidx<numPlanarSurfaces; sidx++) {
            planarInfo_t *p=&planarSurfaces[sidx];
            dsurface_t *ds=&drawSurfaces[p->surfaceNum];
            int sWs=ds->lightmapWidth*scale, sHs=ds->lightmapHeight*scale, Hs=LIGHTMAP_HEIGHT*scale, Ws=LIGHTMAP_WIDTH*scale, oXs=ds->lightmapOffset[0][0]*scale, oYs=ds->lightmapOffset[0][1]*scale;
            for (int ys=0; ys<sHs; ys++) {
                for (int xs=0; xs<sWs; xs++) {
                    float px=((float)xs+0.5f)/scale, py=((float)ys+0.5f)/scale, col[3];
                    int pa=(ds->lightmapNum[0]*Hs+oYs+ys)*Ws+oXs+xs;
                    if (GetFilteredTexel(sidx,px,py,col,lightFloats)) {
                        VectorCopy(col,&tA[pa*3]);
                        tM[pa]=ds->surfaceType;
                    } else {
                        tM[pa]=0;
                    }
                }
            }
        }
    }
    st->atlasA=clCreateBuffer(g_clContext, CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR, aB, tA, &err);
    st->atlasB=clCreateBuffer(g_clContext, CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR, aB, tA, &err);
    st->maskBuf=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, mB, tM, &err);
    if (scale>1) {
        Q_Free(tA);
        Q_Free(tM);
    }

    // Upload deluxe directions and surface normals (same upscale logic, guarded by deluxeFloats)
    if (deluxeFloats) {
        float *tdA = deluxeFloats;
        float *tnA = normalFloats;
        if (scale > 1) {
            tdA = Q_Alloc(aB);
            if (tnA) tnA = Q_Alloc(aB);
            int nL=totalP1x/(LIGHTMAP_WIDTH*LIGHTMAP_HEIGHT), W=LIGHTMAP_WIDTH, H=LIGHTMAP_HEIGHT, Ws=W*scale, Hs=H*scale;
            #pragma omp parallel for schedule(static)
            for (int m=0; m<nL; m++) for (int ys=0; ys<Hs; ys++) for (int xs=0; xs<Ws; xs++) {
                int ps=(m*Hs+ys)*Ws+xs;
                float fx=((float)xs+0.5f)/scale-0.5f, fy=((float)ys+0.5f)/scale-0.5f;
                int ix0=(int)floorf(fx), iy0=(int)floorf(fy); float tx=fx-ix0, ty=fy-iy0;
                int ix1=max(0,min(W-1,ix0+1)), iy1=max(0,min(H-1,iy0+1)); ix0=max(0,min(W-1,ix0)); iy0=max(0,min(H-1,iy0));
                int i00=(m*H+iy0)*W+ix0, i10=(m*H+iy0)*W+ix1, i01=(m*H+iy1)*W+ix0, i11=(m*H+iy1)*W+ix1;
                float w00=(1-tx)*(1-ty), w10=tx*(1-ty), w01=(1-tx)*ty, w11=tx*ty;
                if (lightAlphaMask[i00]==0) w00=0; 
                if (lightAlphaMask[i10]==0) w10=0;
                if (lightAlphaMask[i01]==0) w01=0; 
                if (lightAlphaMask[i11]==0) w11=0;
                float sW=w00+w10+w01+w11;
                if (sW>0.01f) {
                    float iW=1.0f/sW;
                    float ddx=(w00*deluxeFloats[i00*3]+w10*deluxeFloats[i10*3]+w01*deluxeFloats[i01*3]+w11*deluxeFloats[i11*3])*iW;
                    float ddy=(w00*deluxeFloats[i00*3+1]+w10*deluxeFloats[i10*3+1]+w01*deluxeFloats[i01*3+1]+w11*deluxeFloats[i11*3+1])*iW;
                    float ddz=(w00*deluxeFloats[i00*3+2]+w10*deluxeFloats[i10*3+2]+w01*deluxeFloats[i01*3+2]+w11*deluxeFloats[i11*3+2])*iW;
                    float dlen=sqrtf(ddx*ddx+ddy*ddy+ddz*ddz);
                    if (dlen>0.001f) { tdA[ps*3]=ddx/dlen; tdA[ps*3+1]=ddy/dlen; tdA[ps*3+2]=ddz/dlen; }
                    else { tdA[ps*3]=deluxeFloats[i00*3]; tdA[ps*3+1]=deluxeFloats[i00*3+1]; tdA[ps*3+2]=deluxeFloats[i00*3+2]; }
                    if (normalFloats && tnA) {
                        float nnx=(w00*normalFloats[i00*3]+w10*normalFloats[i10*3]+w01*normalFloats[i01*3]+w11*normalFloats[i11*3])*iW;
                        float nny=(w00*normalFloats[i00*3+1]+w10*normalFloats[i10*3+1]+w01*normalFloats[i01*3+1]+w11*normalFloats[i11*3+1])*iW;
                        float nnz=(w00*normalFloats[i00*3+2]+w10*normalFloats[i10*3+2]+w01*normalFloats[i01*3+2]+w11*normalFloats[i11*3+2])*iW;
                        float nlen=sqrtf(nnx*nnx+nny*nny+nnz*nnz);
                        if (nlen>0.001f) { tnA[ps*3]=nnx/nlen; tnA[ps*3+1]=nny/nlen; tnA[ps*3+2]=nnz/nlen; }
                        else { tnA[ps*3]=normalFloats[i00*3]; tnA[ps*3+1]=normalFloats[i00*3+1]; tnA[ps*3+2]=normalFloats[i00*3+2]; }
                    }
                } else {
                    int in=(lightAlphaMask[i00]!=0)?i00:(lightAlphaMask[i10]!=0?i10:(lightAlphaMask[i01]!=0?i01:i11));
                    tdA[ps*3]=deluxeFloats[in*3]; tdA[ps*3+1]=deluxeFloats[in*3+1]; tdA[ps*3+2]=deluxeFloats[in*3+2];
                    if (normalFloats && tnA) { tnA[ps*3]=normalFloats[in*3]; tnA[ps*3+1]=normalFloats[in*3+1]; tnA[ps*3+2]=normalFloats[in*3+2]; }
                }
            }
        }
        st->deluxeA = clCreateBuffer(g_clContext, CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR, aB, tdA, &err);
        st->deluxeB = clCreateBuffer(g_clContext, CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR, aB, tdA, &err);
        if (normalFloats && tnA) {
            st->normalA = clCreateBuffer(g_clContext, CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR, aB, tnA, &err);
            st->normalB = clCreateBuffer(g_clContext, CL_MEM_READ_WRITE|CL_MEM_COPY_HOST_PTR, aB, tnA, &err);
        }
        if (scale>1) { Q_Free(tdA); if (tnA && tnA != normalFloats) Q_Free(tnA); }
    }

    GpuPlanarSurface_t *cPs = Q_Alloc(numPlanarSurfaces*sizeof(GpuPlanarSurface_t)); int tL=0; float fS=scale, sh=(0.5f/fS)-0.5f;
    for (s=0; s<numPlanarSurfaces; s++) {
        planarInfo_t *p=&planarSurfaces[s]; GpuPlanarSurface_t *g=&cPs[s];
        g->originX=p->origin[0]+sh*p->vecs[0][0]+sh*p->vecs[1][0]; g->originY=p->origin[1]+sh*p->vecs[0][1]+sh*p->vecs[1][1]; g->originZ=p->origin[2]+sh*p->vecs[0][2]+sh*p->vecs[1][2];
        g->vecs0X=p->vecs[0][0]/fS; g->vecs0Y=p->vecs[0][1]/fS; g->vecs0Z=p->vecs[0][2]/fS; g->vecs1X=p->vecs[1][0]/fS; g->vecs1Y=p->vecs[1][1]/fS; g->vecs1Z=p->vecs[1][2]/fS;
        g->invMagSq0=p->invMagSq[0]*fS*fS; g->invMagSq1=p->invMagSq[1]*fS*fS; g->width=p->width*scale; g->height=p->height*scale; g->lmNum=p->lmNum; g->lmOffX=p->lmOffset[0]*scale; g->lmOffY=p->lmOffset[1]*scale;
        tL+=p->numPartners;
    }
    st->surfacesBuf=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, numPlanarSurfaces*sizeof(GpuPlanarSurface_t), cPs, &err); Q_Free(cPs);
    int *off=Q_Alloc((numPlanarSurfaces+1)*sizeof(int)), *dat=Q_Alloc((tL>0?tL:1)*sizeof(int)); off[0]=0;
    for(s=0;s<numPlanarSurfaces;s++) { int b=off[s]; for(int i=0;i<planarSurfaces[s].numPartners;i++) dat[b+i]=planarSurfaces[s].partners[i]; off[s+1]=b+planarSurfaces[s].numPartners; }
    st->partnerOffsets=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, (numPlanarSurfaces+1)*sizeof(int), off, &err);
    st->partnerData=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, (tL>0?tL:1)*sizeof(int), dat, &err); Q_Free(off); Q_Free(dat);
    int *pS=Q_Alloc(totalP*sizeof(int)), *pX=Q_Alloc(totalP*sizeof(int)), *pY=Q_Alloc(totalP*sizeof(int)), *vL=Q_Alloc(totalP*sizeof(int));
    memset(pS, -1, totalP*sizeof(int)); int nV=0; int W=LIGHTMAP_WIDTH*scale, H=LIGHTMAP_HEIGHT*scale;
    for (s=0; s<numPlanarSurfaces; s++) {
        dsurface_t *ds=&drawSurfaces[planarSurfaces[s].surfaceNum]; 
        int lm=ds->lightmapNum[0], sW=ds->lightmapWidth*scale, sH=ds->lightmapHeight*scale, oX=ds->lightmapOffset[0][0]*scale, oY=ds->lightmapOffset[0][1]*scale;
        qboolean needsFilter = (planarSurfaces[s].smoothingRadius > 0.0f || game->antialiasingPasses > 0);
        
        for(y=0;y<sH;y++) {
            for(x=0;x<sW;x++) { 
                int p=(lm*H+oY+y)*W+oX+x, p1=(lm*LIGHTMAP_HEIGHT+(oY+y)/scale)*LIGHTMAP_WIDTH+(oX+x)/scale; 
                if(lightAlphaMask[p1]==0) continue; 
                pS[p]=s; pX[p]=x; pY[p]=y; 
                if (needsFilter) vL[nV++]=p; 
            }
        }
    }
    st->numValid=nV; st->validList=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, nV*sizeof(int), vL, &err);
    float *radii = Q_Alloc(numPlanarSurfaces * sizeof(float));
    for (s = 0; s < numPlanarSurfaces; s++) radii[s] = planarSurfaces[s].smoothingRadius;
    st->radiiBuf = clCreateBuffer(g_clContext, CL_MEM_READ_ONLY | CL_MEM_COPY_HOST_PTR, numPlanarSurfaces * sizeof(float), radii, &err);
    Q_Free(radii);
    st->pixelToSurface=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, totalP*sizeof(int), pS, &err);
    st->pixelToX=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, totalP*sizeof(int), pX, &err);
    st->pixelToY=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, totalP*sizeof(int), pY, &err);
    Q_Free(pS); Q_Free(pX); Q_Free(pY); Q_Free(vL);
}

static void RunGpuAAKernel(float *pattern, int numSamples) {
    GpuLightmapState *st = &g_gpuLM; cl_int err; static cl_program prog = NULL;
    if (!prog) { prog = BuildOpenCLProgramWithCommon("aa_filter.cl", ""); if (!prog) return; }
    cl_kernel kernel = clCreateKernel(prog, "aa_filter", &err);
    cl_mem src = st->pingIsA?st->atlasA:st->atlasB, dst = st->pingIsA?st->atlasB:st->atlasA, patB=clCreateBuffer(g_clContext, CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR, (size_t)numSamples*2*sizeof(float), pattern, &err);
    int a=0; clSetKernelArg(kernel,a++,sizeof(cl_mem),&src); clSetKernelArg(kernel,a++,sizeof(cl_mem),&dst); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->maskBuf); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->surfacesBuf);
    clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->partnerData); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->partnerOffsets); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->validList); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->pixelToSurface);
    clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->pixelToX); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->pixelToY); clSetKernelArg(kernel,a++,sizeof(cl_mem),&patB); clSetKernelArg(kernel,a++,sizeof(cl_mem),&st->radiiBuf);
    float uS=(float)st->upscale; clSetKernelArg(kernel,a++,sizeof(int),&numSamples); clSetKernelArg(kernel,a++,sizeof(float),&uS);
    size_t gS=(size_t)st->numValid; clEnqueueNDRangeKernel(g_clQueue, kernel, 1, NULL, &gS, NULL, 0, NULL, NULL); clFinish(g_clQueue); st->pingIsA^=1; clReleaseMemObject(patB); clReleaseKernel(kernel);
}

static void RunGpuSmoothKernel(void) {
    GpuLightmapState *st = &g_gpuLM; cl_int err;
    static cl_program prog=NULL;
    if(!prog) {
        prog=BuildOpenCLProgramWithCommon("smooth_filter.cl", "");
        if(!prog) return;
    }
    cl_kernel k=clCreateKernel(prog, "smooth_filter", &err);
    cl_mem src=st->pingIsA?st->atlasA:st->atlasB, dst=st->pingIsA?st->atlasB:st->atlasA;
    cl_mem dSrc=st->pingIsA?st->deluxeA:st->deluxeB, dDst=st->pingIsA?st->deluxeB:st->deluxeA;
    cl_mem nSrc=st->pingIsA?st->normalA:st->normalB, nDst=st->pingIsA?st->normalB:st->normalA;
    int a=0; clSetKernelArg(k,a++,sizeof(cl_mem),&src); clSetKernelArg(k,a++,sizeof(cl_mem),&dst); clSetKernelArg(k,a++,sizeof(cl_mem),&st->maskBuf); clSetKernelArg(k,a++,sizeof(cl_mem),&st->surfacesBuf);
    clSetKernelArg(k,a++,sizeof(cl_mem),&st->partnerData); clSetKernelArg(k,a++,sizeof(cl_mem),&st->partnerOffsets); clSetKernelArg(k,a++,sizeof(cl_mem),&st->validList); clSetKernelArg(k,a++,sizeof(cl_mem),&st->pixelToSurface);
    clSetKernelArg(k,a++,sizeof(cl_mem),&st->pixelToX); clSetKernelArg(k,a++,sizeof(cl_mem),&st->pixelToY); clSetKernelArg(k,a++,sizeof(cl_mem),&st->radiiBuf);
    float uS=(float)st->upscale; clSetKernelArg(k,a++,sizeof(float),&uS);
    // Deluxe/normal direction smoothing buffers (NULL-safe: kernel checks internally)
    clSetKernelArg(k,a++,sizeof(cl_mem),&dSrc); clSetKernelArg(k,a++,sizeof(cl_mem),&dDst);
    clSetKernelArg(k,a++,sizeof(cl_mem),&nSrc); clSetKernelArg(k,a++,sizeof(cl_mem),&nDst);
    size_t gS=(size_t)st->numValid; clEnqueueNDRangeKernel(g_clQueue, k, 1, NULL, &gS, NULL, 0, NULL, NULL); clFinish(g_clQueue); st->pingIsA^=1; clReleaseKernel(k);
}


void AntiAliasLightmapsGPU(int p) {
    float pat[16];
    for(int i=0; i<8; i++) {
        pat[i*2]=ssPattern8[i][0];
        pat[i*2+1]=ssPattern8[i][1];
    }
    for(int i=0; i<p; i++) {
        RunGpuAAKernel(pat, 8);
    }
}
void SmoothLightmapsGPU(void) { RunGpuSmoothKernel(); }

static void FilterPlanarSurfaceHighFidelityCPU(int sIdx, float radius, const float *tF, int aaP, int smP) {
    dsurface_t *ds=&drawSurfaces[planarSurfaces[sIdx].surfaceNum]; int W=ds->lightmapWidth, H=ds->lightmapHeight; if(W<=0||H<=0)return; int W2=W*2, H2=H*2;
    float *g2=Q_Alloc(W2*H2*3*sizeof(float)), *b2=Q_Alloc(W2*H2*3*sizeof(float)); byte *m2=Q_Alloc(W2*H2), *bm2=Q_Alloc(W2*H2);
    float *g2dir = deluxeFloats ? Q_Alloc(W2*H2*3*sizeof(float)) : NULL; float *b2dir = deluxeFloats ? Q_Alloc(W2*H2*3*sizeof(float)) : NULL;
    float *g2nrm = normalFloats ? Q_Alloc(W2*H2*3*sizeof(float)) : NULL; float *b2nrm = normalFloats ? Q_Alloc(W2*H2*3*sizeof(float)) : NULL;
    if(!g2||!b2||!m2||!bm2){
        if(g2)Q_Free(g2);
        if(b2)Q_Free(b2);
        if(m2)Q_Free(m2);
        if(bm2)Q_Free(bm2);
        if(g2dir)Q_Free(g2dir);
        if(b2dir)Q_Free(b2dir);
        if(g2nrm)Q_Free(g2nrm);
        if(b2nrm)Q_Free(b2nrm);
        return;
    }
    for(int Y=0;Y<H2;Y++) {
        for(int X=0;X<W2;X++) { 
            float px=(X+0.5f)*0.5f, py=(Y+0.5f)*0.5f, col[3], dir[3], nrm[3]; 
            if(GetFilteredTexel(sIdx,px,py,col,tF)){
                m2[Y*W2+X]=ds->surfaceType;
                VectorCopy(col,&g2[(Y*W2+X)*3]);
                if (deluxeFloats) {
                    if(GetFilteredTexel(sIdx,px,py,dir,deluxeFloats)) {
                        VectorCopy(dir,&g2dir[(Y*W2+X)*3]);
                    } else {
                        VectorClear(&g2dir[(Y*W2+X)*3]);
                    }
                }
                if (normalFloats) {
                    if(GetFilteredTexel(sIdx,px,py,nrm,normalFloats)) {
                        VectorCopy(nrm,&g2nrm[(Y*W2+X)*3]);
                    } else {
                        VectorClear(&g2nrm[(Y*W2+X)*3]);
                    }
                }
            } else {
                m2[Y*W2+X]=0;
                VectorClear(&g2[(Y*W2+X)*3]);
                if (deluxeFloats) VectorClear(&g2dir[(Y*W2+X)*3]);
                if (normalFloats) VectorClear(&g2nrm[(Y*W2+X)*3]);
            } 
        }
    }
    int totP=aaP+smP; float sig=radius*2/3.0f; if(sig<1)sig=1; int kR=min(32,(int)ceilf(radius*2)); float gK[65][65], gKS=0;
    for(int j=-kR;j<=kR;j++) for(int i=-kR;i<=kR;i++) { gK[j+kR][i+kR]=expf(-(float)(i*i+j*j)/(2*sig*sig)); gKS+=gK[j+kR][i+kR]; }
    for(int j=0;j<=kR*2;j++) for(int i=0;i<=kR*2;i++) gK[j][i]/=gKS;
    for(int pass=0;pass<totP;pass++) {
        qboolean isAA=(pass<aaP); for(int Y=0;Y<H2;Y++) for(int X=0;X<W2;X++) {
            if(m2[Y*W2+X]==0){bm2[Y*W2+X]=0;continue;} float sC[3]={0,0,0}, sD[3]={0,0,0}, sN[3]={0,0,0}, sW=0, sDW=0;
            if(isAA) for(int k=0;k<8;k++) { 
                float px=X+ssPattern8[k][0]*radius*2, py=Y+ssPattern8[k][1]*radius*2; int ix=(int)roundf(px), iy=(int)roundf(py);
                if(ix>=0&&ix<W2&&iy>=0&&iy<H2 && m2[iy*W2+ix]!=0) { 
                    VectorAdd(sC,&g2[(iy*W2+ix)*3],sC); sW+=1; 
                    float lum = 0.2126f * g2[(iy*W2+ix)*3] + 0.7152f * g2[(iy*W2+ix)*3+1] + 0.0722f * g2[(iy*W2+ix)*3+2];
                    if (deluxeFloats) VectorMA(sD, lum, &g2dir[(iy*W2+ix)*3], sD);
                    if (normalFloats) VectorMA(sN, lum, &g2nrm[(iy*W2+ix)*3], sN);
                    sDW += lum;
                } else { 
                    float sX=(px+0.5f)*0.5f, sY=(py+0.5f)*0.5f, c[3], d[3], n[3]; 
                    if(GetFilteredTexel(sIdx,sX,sY,c,tF)){
                        VectorAdd(sC,c,sC); sW+=1;
                        float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
                        if (deluxeFloats && GetFilteredTexel(sIdx,sX,sY,d,deluxeFloats)) VectorMA(sD, lum, d, sD);
                        if (normalFloats && GetFilteredTexel(sIdx,sX,sY,n,normalFloats)) VectorMA(sN, lum, n, sN);
                        sDW += lum;
                    } 
                }
            } else for(int j=-kR;j<=kR;j++) for(int i=-kR;i<=kR;i++) { 
                float w=gK[j+kR][i+kR]; int ix=X+i, iy=Y+j;
                if(ix>=0&&ix<W2&&iy>=0&&iy<H2 && m2[iy*W2+ix]!=0) { 
                    VectorMA(sC,w,&g2[(iy*W2+ix)*3],sC); sW+=w; 
                    float lum = 0.2126f * g2[(iy*W2+ix)*3] + 0.7152f * g2[(iy*W2+ix)*3+1] + 0.0722f * g2[(iy*W2+ix)*3+2];
                    if (deluxeFloats) VectorMA(sD, w*lum, &g2dir[(iy*W2+ix)*3], sD);
                    if (normalFloats) VectorMA(sN, w*lum, &g2nrm[(iy*W2+ix)*3], sN);
                    sDW += w*lum;
                } else { 
                    float sX=(ix+0.5f)*0.5f, sY=(iy+0.5f)*0.5f, c[3], d[3], n[3]; 
                    if(GetFilteredTexel(sIdx,sX,sY,c,tF)){
                        VectorMA(sC,w,c,sC); sW+=w;
                        float lum = 0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2];
                        if (deluxeFloats && GetFilteredTexel(sIdx,sX,sY,d,deluxeFloats)) VectorMA(sD, w*lum, d, sD);
                        if (normalFloats && GetFilteredTexel(sIdx,sX,sY,n,normalFloats)) VectorMA(sN, w*lum, n, sN);
                        sDW += w*lum;
                    } 
                }
            }
            if(sW>0.0001f){
                bm2[Y*W2+X]=ds->surfaceType;VectorScale(sC,1/sW,&b2[(Y*W2+X)*3]);
                if (deluxeFloats) {
                    if (sDW>0.0001f && VectorLength(sD)>0.001f) { VectorNormalize(sD, &b2dir[(Y*W2+X)*3]); }
                    else { VectorCopy(&g2dir[(Y*W2+X)*3], &b2dir[(Y*W2+X)*3]); }
                }
                if (normalFloats) {
                    if (sDW>0.0001f && VectorLength(sN)>0.001f) { VectorNormalize(sN, &b2nrm[(Y*W2+X)*3]); }
                    else { VectorCopy(&g2nrm[(Y*W2+X)*3], &b2nrm[(Y*W2+X)*3]); }
                }
            } else bm2[Y*W2+X]=0;
        }
        memcpy(g2,b2,W2*H2*3*sizeof(float)); memcpy(m2,bm2,W2*H2);
        if (deluxeFloats) memcpy(g2dir,b2dir,W2*H2*3*sizeof(float));
        if (normalFloats) memcpy(g2nrm,b2nrm,W2*H2*3*sizeof(float));
    }
    for(int y=0;y<H;y++) for(int x=0;x<W;x++) { 
        int p=(ds->lightmapNum[0]*LIGHTMAP_HEIGHT+ds->lightmapOffset[0][1]+y)*LIGHTMAP_WIDTH+ds->lightmapOffset[0][0]+x; if(lightAlphaMask[p]!=ds->surfaceType)continue;
        float sC[3]={0,0,0}, sD[3]={0,0,0}, sN[3]={0,0,0}, sW=0, sDW=0; 
        for(int dy=0;dy<2;dy++) for(int dx=0;dx<2;dx++) { 
            int X=x*2+dx, Y=y*2+dy; 
            if(m2[Y*W2+X]!=0){
                VectorAdd(sC,&g2[(Y*W2+X)*3],sC); sW+=1;
                float lum = 0.2126f * g2[(Y*W2+X)*3] + 0.7152f * g2[(Y*W2+X)*3+1] + 0.0722f * g2[(Y*W2+X)*3+2];
                if (deluxeFloats) VectorMA(sD, lum, &g2dir[(Y*W2+X)*3], sD);
                if (normalFloats) VectorMA(sN, lum, &g2nrm[(Y*W2+X)*3], sN);
                sDW += lum;
            } 
        }
        if(sW>0.01f) {
            VectorScale(sC,1/sW,&lightFloats[p*3]);
            if (deluxeFloats) {
                if (sDW>0.0001f && VectorLength(sD)>0.001f) { VectorNormalize(sD, &deluxeFloats[p*3]); }
            }
            if (normalFloats) {
                if (sDW>0.0001f && VectorLength(sN)>0.001f) { VectorNormalize(sN, &normalFloats[p*3]); }
            }
        }
    }
    Q_Free(g2); Q_Free(m2); Q_Free(b2); Q_Free(bm2);
    if (g2dir) Q_Free(g2dir); 
    if (b2dir) Q_Free(b2dir);
    if (g2nrm) Q_Free(g2nrm); 
    if (b2nrm) Q_Free(b2nrm);
}

static float GetGroupTexelSize(const int *surfList, int numSurfs) {
    float tW = 0, tUV = 0;
    for (int s = 0; s < numSurfs; s++) {
        dsurface_t *ds = &drawSurfaces[surfList[s]];
        if (ds->numIndexes == 0) continue;
        for (int j = 0; j < ds->numIndexes; j += 3) {
            for (int k = 0; k < 3; k++) {
                drawVert_t *v0 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + k]];
                drawVert_t *v1 = &drawVerts[ds->firstVert + drawIndexes[ds->firstIndex + j + ((k + 1) % 3)]];
                vec3_t dW; VectorSubtract(v0->xyz, v1->xyz, dW);
                float wD = VectorLength(dW);
                float dU = (v0->lightmap[0][0] - v1->lightmap[0][0]) * LIGHTMAP_WIDTH;
                float dV = (v0->lightmap[0][1] - v1->lightmap[0][1]) * LIGHTMAP_HEIGHT;
                float uvD = sqrtf(dU * dU + dV * dV);
                if (uvD > 0.001f) {
                    tW += wD;
                    tUV += uvD;
                }
            }
        }
    }
    return (tUV > 0.001f) ? clamp(tW / tUV, 0.1f, 256.0f) : (float)game->defaultSampleSize;
}

static voxelPoint_t *LoadGroupVoxelPoints(const int *surfList, int numSurfs, int *outTotalPoints, int **outPointSurf) {
    int total = 0;
    for (int i = 0; i < numSurfs; i++) {
        int count = 0;
        voxelPoint_t *pts = VoxelCache_Load(surfList[i], &count);
        if (pts) {
            total += count;
            Q_Free(pts);
        }
    }
    if (total == 0) {
        *outTotalPoints = 0;
        *outPointSurf = NULL;
        return NULL;
    }

    voxelPoint_t *allPoints = Q_Alloc(total * sizeof(voxelPoint_t));
    int *pointSurf = Q_Alloc(total * sizeof(int));
    int offset = 0;

    for (int i = 0; i < numSurfs; i++) {
        int count = 0;
        voxelPoint_t *pts = VoxelCache_Load(surfList[i], &count);
        if (pts && count > 0) {
            memcpy(&allPoints[offset], pts, count * sizeof(voxelPoint_t));
            for (int k = 0; k < count; k++) {
                pointSurf[offset + k] = surfList[i];
            }
            offset += count;
            Q_Free(pts);
        }
    }

    *outTotalPoints = total;
    *outPointSurf = pointSurf;
    return allPoints;
}

static void ProcessTrisoupVolumetricGPU(const int *surfList, int numSurfs, float radius, float *tempFloats, int aaPasses, int smoothPasses, cl_kernel dK, cl_kernel fK) {
    if (numSurfs <= 0) return;
    if (aaPasses <= 0 && smoothPasses <= 0) return;
    float tS = GetGroupTexelSize(surfList, numSurfs), eR = (smoothPasses > 0) ? TRISOUP_SMOOTH_CHEAT(radius) : radius, sR = eR * tS;
    if (sR < 0.1f) return;
    float vS = sR, mDSq = sR*sR, sig = sR/3.0f, tS2 = 2*sig*sig;
    if (sig < 0.1f) sig = 0.1f;
    int nP = 0;
    int *pointSurf = NULL;
    voxelPoint_t *cP = LoadGroupVoxelPoints(surfList, numSurfs, &nP, &pointSurf);
    if (!cP || nP == 0) {
        if (cP) Q_Free(cP);
        if (pointSurf) Q_Free(pointSurf);
        return;
    }
    int N = nP, nS = (aaPasses > 0) ? 8 : 1;
    ThreadLock();
    _printf(".");
    fflush(stdout);
    ThreadUnlock();
    float *tP=Q_Alloc(N*3*4), *tN=Q_Alloc(N*3*4), *tC=Q_Alloc(N*3*4);
    int *vL=Q_Alloc(N*4), *tX=Q_Alloc(N*4), *tY=Q_Alloc(N*4);
    float *jP=Q_Alloc((size_t)N*nS*3*4), *jN=Q_Alloc((size_t)N*nS*3*4);
    byte *jV=Q_Alloc((size_t)N*nS);
    float *tD=deluxeFloats?Q_Alloc(N*3*4):NULL, *tNr=normalFloats?Q_Alloc(N*3*4):NULL;
    if (!tP||!tN||!tC||!vL||!tX||!tY||!jP||!jN||!jV) { 
        Q_Free(tP);
        Q_Free(tN);
        Q_Free(tC);
        Q_Free(vL);
        Q_Free(tX);
        Q_Free(tY);
        Q_Free(jP);
        Q_Free(jN);
        Q_Free(jV);
        Q_Free(cP);
        if (pointSurf) Q_Free(pointSurf);
        if(tD) Q_Free(tD);
        if(tNr) Q_Free(tNr);
        return; 
    }
    memset(jV, 0, (size_t)N*nS);
    vec3_t gMin={99999,99999,99999}, gMax={-99999,-99999,-99999};
    for (int i=0; i<N; i++) {
        int p = cP[i].pixelIndex;
        vL[i]=p;
        int s = pointSurf[i];
        dsurface_t *ds = &drawSurfaces[s];
        int lL=p%(LIGHTMAP_WIDTH*LIGHTMAP_HEIGHT);
        tX[i]=lL%LIGHTMAP_WIDTH-ds->lightmapOffset[0][0];
        tY[i]=lL/LIGHTMAP_WIDTH-ds->lightmapOffset[0][1];
        VectorCopy(cP[i].pos, &tP[i*3]);
        VectorCopy(cP[i].normal, &tN[i*3]);
        for (int k=0; k<3; k++) {
            gMin[k]=min(gMin[k],tP[i*3+k]);
            gMax[k]=max(gMax[k],tP[i*3+k]);
        }
        VectorCopy(cP[i].pos, &jP[i*nS*3]);
        VectorCopy(cP[i].normal, &jN[i*nS*3]);
        jV[i*nS]=1;
    }
    if (aaPasses > 0) {
        #pragma omp parallel for schedule(dynamic, 64)
        for (int i=0; i<N; i++) {
            int s = pointSurf[i];
            dsurface_t *ds = &drawSurfaces[s];
            for (int k=1; k<nS; k++) {
                float st[2] = { (float)ds->lightmapOffset[0][0]+tX[i]+0.5f+ssPattern8[k][0]*radius, (float)ds->lightmapOffset[0][1]+tY[i]+0.5f+ssPattern8[k][1]*radius };
                if (TriSoupSamplePoint(ds, st, &jP[(i*nS+k)*3], &jN[(i*nS+k)*3], NULL)) jV[i*nS+k]=1;
            }
        }
    }
    for (int k=0; k<3; k++) { gMin[k]-=vS; gMax[k]+=vS; } float mR=0.1f; for(int k=0;k<3;k++) mR=max(mR, gMax[k]-gMin[k]);
    if (vS<1.0f) vS=1.0f; 
    if (mR/vS>128.0f) vS=mR/128.0f;
    int gD[3]; for(int k=0;k<3;k++){ gD[k]=(int)ceilf((gMax[k]-gMin[k])/vS); if(gD[k]<1)gD[k]=1; }
    size_t nB=(size_t)gD[0]*gD[1]*gD[2], gS1=(size_t)gD[1]*gD[2], gS2=(size_t)gD[2];
    int *bC=calloc(nB, 4), *bS=Q_Alloc(nB*4), *sT=Q_Alloc(N*4), *wP=Q_Alloc(nB*4);
    if (!bC||!bS||!sT||!wP) { 
        if(bC) free(bC); 
        Q_Free(bS); Q_Free(sT); Q_Free(wP); Q_Free(tP); Q_Free(tN); Q_Free(tC); Q_Free(vL); Q_Free(tX); Q_Free(tY); Q_Free(jP); Q_Free(jN); Q_Free(jV); Q_Free(cP); 
        if (pointSurf) Q_Free(pointSurf);
        if(tD) Q_Free(tD);
        if(tNr) Q_Free(tNr);
        return; 
    }
    for (int i=0; i<N; i++) { int v[3]; for(int k=0;k<3;k++) v[k]=(int)((tP[i*3+k]-gMin[k])/vS); if(v[0]>=0&&v[0]<gD[0]&&v[1]>=0&&v[1]<gD[1]&&v[2]>=0&&v[2]<gD[2]) bC[(size_t)v[0]*gS1+v[1]*gS2+v[2]]++; }
    bS[0]=0; for(size_t i=1;i<nB;i++) bS[i]=bS[i-1]+bC[i-1]; memcpy(wP, bS, nB*4);
    for (int i=0; i<N; i++) { int v[3]; for(int k=0;k<3;k++) v[k]=(int)((tP[i*3+k]-gMin[k])/vS); if(v[0]>=0&&v[0]<gD[0]&&v[1]>=0&&v[1]<gD[1]&&v[2]>=0&&v[2]<gD[2]) sT[wP[(size_t)v[0]*gS1+v[1]*gS2+v[2]]++]=i; }
    
    cl_int err;
    size_t nf3=(size_t)N*3*4, bBy=nB*4;
    cl_mem btP=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,nf3,tP,&err);
    cl_mem btN=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,nf3,tN,&err);
    cl_mem bjP=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,(size_t)N*nS*3*4,jP,&err);
    cl_mem bjN=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,(size_t)N*nS*3*4,jN,&err);
    cl_mem bjV=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,(size_t)N*nS,jV,&err);
    cl_mem bbS=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,bBy,bS,&err);
    cl_mem bbC=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,bBy,bC,&err);
    cl_mem bsT=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,(size_t)N*4,sT,&err);
    cl_mem bOut=clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,nf3,NULL,&err);
    cl_mem bOutD=deluxeFloats?clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,nf3,NULL,&err):NULL;
    cl_mem bOutN=normalFloats?clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,nf3,NULL,&err):NULL;
    cl_mem bvL=clCreateBuffer(g_clContext,CL_MEM_READ_ONLY|CL_MEM_COPY_HOST_PTR,(size_t)N*4,vL,&err);
    cl_mem btC=clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,nf3,NULL,&err);
    cl_mem btD=deluxeFloats?clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,nf3,NULL,&err):NULL;
    cl_mem btNr=normalFloats?clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,nf3,NULL,&err):NULL;
    cl_mem bDen=clCreateBuffer(g_clContext,CL_MEM_READ_WRITE,(size_t)N*4,NULL,&err);
    
    if (btP && btN && bjP && bjN && bjV && bbS && bbC && bsT && bOut && bvL && btC && bDen) {
        for (int p=0; p<aaPasses+smoothPasses; p++) {
            int smp=(p<aaPasses)?8:1; 
            for(int i=0;i<N;i++) { 
                float *src = (p == 0) ? tempFloats : lightFloats;
                VectorCopy(&src[vL[i]*3],&tC[i*3]); 
                if(deluxeFloats) VectorCopy(&deluxeFloats[vL[i]*3],&tD[i*3]);
                if(normalFloats) VectorCopy(&normalFloats[vL[i]*3],&tNr[i*3]);
            }
            clEnqueueWriteBuffer(g_clQueue,btC,CL_TRUE,0,nf3,tC,0,NULL,NULL);
            if(deluxeFloats) clEnqueueWriteBuffer(g_clQueue,btD,CL_TRUE,0,nf3,tD,0,NULL,NULL);
            if(normalFloats) clEnqueueWriteBuffer(g_clQueue,btNr,CL_TRUE,0,nf3,tNr,0,NULL,NULL);
            
            int da=0;
            clSetKernelArg(dK,da++,sizeof(cl_mem),&btP);
            clSetKernelArg(dK,da++,sizeof(cl_mem),&btN);
            clSetKernelArg(dK,da++,sizeof(cl_mem),&bbS);
            clSetKernelArg(dK,da++,sizeof(cl_mem),&bbC);
            clSetKernelArg(dK,da++,sizeof(cl_mem),&bsT);
            clSetKernelArg(dK,da++,sizeof(cl_mem),&bDen);
            for(int k=0;k<3;k++) clSetKernelArg(dK,da++,4,&gMin[k]);
            clSetKernelArg(dK,da++,4,&vS);
            for(int k=0;k<3;k++) clSetKernelArg(dK,da++,4,&gD[k]);
            clSetKernelArg(dK,da++,4,&mDSq);
            clSetKernelArg(dK,da++,4,&tS2);
            float aM=AA_ANGLE_MATCH_COS;
            clSetKernelArg(dK,da++,4,&aM);
            clSetKernelArg(dK,da++,4,&N);
            size_t gS=(size_t)N;
            clEnqueueNDRangeKernel(g_clQueue,dK,1,NULL,&gS,NULL,0,NULL,NULL);
            
            int fa=0;
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&btP);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&btN);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bjP);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bjN);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bjV);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&btC);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bDen);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bbS);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bbC);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bsT);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bOut);
            clSetKernelArg(fK,fa++,sizeof(cl_mem),&bvL);
            for(int k=0;k<3;k++) clSetKernelArg(fK,fa++,4,&gMin[k]);
            clSetKernelArg(fK,fa++,4,&vS);
            for(int k=0;k<3;k++) clSetKernelArg(fK,fa++,4,&gD[k]);
            clSetKernelArg(fK,fa++,4,&mDSq);
            clSetKernelArg(fK,fa++,4,&tS2);
            clSetKernelArg(fK,fa++,4,&aM);
            clSetKernelArg(fK,fa++,4,&smp);
            clSetKernelArg(fK,fa++,4,&N);
            cl_mem dNULL=NULL;
            if(deluxeFloats){
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&btD);
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&bOutD);
            } else {
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&dNULL);
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&dNULL);
            }
            if(normalFloats){
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&btNr);
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&bOutN);
            } else {
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&dNULL);
                clSetKernelArg(fK,fa++,sizeof(cl_mem),&dNULL);
            }
            
            clEnqueueNDRangeKernel(g_clQueue,fK,1,NULL,&gS,NULL,0,NULL,NULL);
            clFinish(g_clQueue);
            
            clEnqueueReadBuffer(g_clQueue,bOut,CL_TRUE,0,nf3,tC,0,NULL,NULL);
            for(int i=0;i<N;i++) VectorCopy(&tC[i*3],&lightFloats[vL[i]*3]);
            if(deluxeFloats) {
                clEnqueueReadBuffer(g_clQueue,bOutD,CL_TRUE,0,nf3,tD,0,NULL,NULL);
                for(int i=0;i<N;i++) VectorCopy(&tD[i*3],&deluxeFloats[vL[i]*3]);
            }
            if(normalFloats) {
                clEnqueueReadBuffer(g_clQueue,bOutN,CL_TRUE,0,nf3,tNr,0,NULL,NULL);
                for(int i=0;i<N;i++) VectorCopy(&tNr[i*3],&normalFloats[vL[i]*3]);
            }
        }
    }
    
    if(btP) clReleaseMemObject(btP);
    if(btN) clReleaseMemObject(btN);
    if(bjP) clReleaseMemObject(bjP);
    if(bjN) clReleaseMemObject(bjN);
    if(bjV) clReleaseMemObject(bjV);
    if(bbS) clReleaseMemObject(bbS);
    if(bbC) clReleaseMemObject(bbC);
    if(bsT) clReleaseMemObject(bsT);
    if(bOut) clReleaseMemObject(bOut);
    if(bvL) clReleaseMemObject(bvL); 
    if(btC) clReleaseMemObject(btC);
    if(bDen) clReleaseMemObject(bDen);
    if(bOutD) clReleaseMemObject(bOutD);
    if(bOutN) clReleaseMemObject(bOutN);
    if(btD) clReleaseMemObject(btD);
    if(btNr) clReleaseMemObject(btNr);
    
    Q_Free(tP);
    Q_Free(tN);
    Q_Free(tC);
    Q_Free(vL);
    Q_Free(tX);
    Q_Free(tY);
    Q_Free(jP);
    Q_Free(jN);
    Q_Free(jV);
    if(bC) free(bC);
    Q_Free(bS);
    Q_Free(sT);
    Q_Free(wP);
    Q_Free(cP);
    if (pointSurf) Q_Free(pointSurf);
    if(tD) Q_Free(tD);
    if(tNr) Q_Free(tNr);
}

static void ProcessTrisoupVolumetricCPU(const int *surfList, int numSurfs, float radius, float *tF, int aaP, int smP) {
    if (numSurfs <= 0) return;
    float tS=GetGroupTexelSize(surfList, numSurfs), eR=(smP>0)?TRISOUP_SMOOTH_CHEAT(radius):radius, sR=eR*tS;
    if(sR<0.1f) return;
    float vS=sR, mDSq=sR*sR, sig=sR/3.0f, tS2=2*sig*sig;
    if(sig<0.1f) sig=0.1f;
    int nP=0;
    int *pointSurf = NULL;
    voxelPoint_t *cP=LoadGroupVoxelPoints(surfList, numSurfs, &nP, &pointSurf);
    if(!cP||nP==0){
        if(cP) Q_Free(cP);
        if(pointSurf) Q_Free(pointSurf);
        return;
    }
    vec3_t gMin={99999,99999,99999}, gMax={-99999,-99999,-99999};
    for(int i=0;i<nP;i++) {
        for(int k=0;k<3;k++) {
            gMin[k]=min(gMin[k],cP[i].pos[k]);
            gMax[k]=max(gMax[k],cP[i].pos[k]);
        }
    }
    for(int k=0;k<3;k++){
        gMin[k]-=vS;
        gMax[k]+=vS;
    }
    int gD[3];
    for(int k=0;k<3;k++){
        gD[k]=(int)ceilf((gMax[k]-gMin[k])/vS);
        if(gD[k]<1) gD[k]=1;
    }
    const size_t gS1=(size_t)gD[1]*gD[2], gS2=(size_t)gD[2], nB=(size_t)gD[0]*gD[1]*gD[2];
    aaTexel_t **fG=calloc(nB,sizeof(aaTexel_t*)), *pool=Q_Alloc(nP*sizeof(aaTexel_t));
    for(int i=0;i<nP;i++) {
        int v[3];
        qboolean b=qtrue;
        for(int k=0;k<3;k++){
            v[k]=(int)((cP[i].pos[k]-gMin[k])/vS);
            if(v[k]<0||v[k]>=gD[k]) b=qfalse;
        }
        if(b){ 
            aaTexel_t *nT=&pool[i];
            VectorCopy(cP[i].pos,nT->pos);
            VectorCopy(cP[i].normal,nT->normal); 
            int p=cP[i].pixelIndex;
            VectorCopy(&tF[p*3],nT->color); 
            if (deluxeFloats) {
                VectorCopy(&deluxeFloats[p*3], nT->dir);
            } else {
                VectorClear(nT->dir);
            }
            if (normalFloats) {
                VectorCopy(&normalFloats[p*3], nT->nrm);
            } else {
                VectorClear(nT->nrm);
            }
            size_t c=(size_t)v[0]*gS1+v[1]*gS2+v[2];
            nT->next=fG[c];
            fG[c]=nT; 
        }
    }
    for(int pass=0;pass<aaP+smP;pass++) {
        qboolean isAA=(pass<aaP);
        for(int i=0;i<nP;i++) {
            vec3_t o, n;
            VectorCopy(cP[i].pos,o);
            VectorCopy(cP[i].normal,n);
            int v[3];
            for(int k=0;k<3;k++) v[k]=(int)((o[k]-gMin[k])/vS);
            float lD=0;
            for(int dx=-1;dx<=1;dx++) {
                for(int dy=-1;dy<=1;dy++) {
                    for(int dz=-1;dz<=1;dz++) {
                        int nx=v[0]+dx, ny=v[1]+dy, nz=v[2]+dz;
                        if(nx>=0&&nx<gD[0]&&ny>=0&&ny<gD[1]&&nz>=0&&nz<gD[2]) {
                            aaTexel_t *c=fG[(size_t)nx*gS1+ny*gS2+nz];
                            while(c) {
                                vec3_t d;
                                VectorSubtract(o,c->pos,d);
                                float dSq=DotProduct(d,d);
                                if(dSq<mDSq) {
                                    float dot=DotProduct(n,c->normal), aW=clamp((dot-AA_ANGLE_MATCH_COS)/(1-AA_ANGLE_MATCH_COS),0.0f,1.0f);
                                    if(aW>0) lD+=expf(-dSq/tS2)*aW;
                                }
                                c=c->next;
                            }
                        }
                    }
                }
            }
            pool[i].density=(lD>0.0001f)?lD:1.0f;
        }
        for(int i=0;i<nP;i++) {
            int p=cP[i].pixelIndex;
            int s=pointSurf[i];
            dsurface_t *ds=&drawSurfaces[s];
            const int nS=isAA?8:1;
            vec3_t fC={0,0,0}, fD={0,0,0}, fN={0,0,0};
            float fW=0, fDW=0;
            for(int k=0;k<nS;k++) {
                vec3_t o, n;
                if(isAA) {
                    float st[2]={(float)ds->lightmapOffset[0][0]+(p%(LIGHTMAP_WIDTH*LIGHTMAP_HEIGHT))%LIGHTMAP_WIDTH-ds->lightmapOffset[0][0]+0.5f+ssPattern8[k][0]*radius, (float)ds->lightmapOffset[0][1]+(p%(LIGHTMAP_WIDTH*LIGHTMAP_HEIGHT))/LIGHTMAP_WIDTH-ds->lightmapOffset[0][1]+0.5f+ssPattern8[k][1]*radius};
                    if(!TriSoupSamplePoint(ds,st,o,n,NULL)) continue;
                } else {
                    VectorCopy(cP[i].pos,o);
                    VectorCopy(cP[i].normal,n);
                }
                int v[3];
                for(int m=0;m<3;m++) v[m]=(int)((o[m]-gMin[m])/vS);
                vec3_t tC={0,0,0}, tD={0,0,0}, tN={0,0,0};
                float tW=0, tDW=0;
                for(int dx=-1;dx<=1;dx++) {
                    for(int dy=-1;dy<=1;dy++) {
                        for(int dz=-1;dz<=1;dz++) {
                            int nx=v[0]+dx, ny=v[1]+dy, nz=v[2]+dz;
                            if(nx>=0&&nx<gD[0]&&ny>=0&&ny<gD[1]&&nz>=0&&nz<gD[2]) {
                                aaTexel_t *c=fG[(size_t)nx*gS1+ny*gS2+nz];
                                while(c) {
                                    vec3_t d;
                                    VectorSubtract(o,c->pos,d);
                                    float dSq=DotProduct(d,d);
                                    if(dSq<mDSq) {
                                        float dot=DotProduct(n,c->normal), aW=clamp((dot-AA_ANGLE_MATCH_COS)/(1-AA_ANGLE_MATCH_COS),0.0f,1.0f);
                                        if(aW>0) { 
                                            float wN=(expf(-dSq/tS2)*aW)/c->density; 
                                            VectorMA(tC,wN,c->color,tC); tW+=wN; 
                                            float lum=0.2126f*c->color[0] + 0.7152f*c->color[1] + 0.0722f*c->color[2];
                                            if (deluxeFloats) VectorMA(tD,wN*lum,c->dir,tD);
                                            if (normalFloats) VectorMA(tN,wN*lum,c->nrm,tN);
                                            tDW+=wN*lum;
                                        }
                                    }
                                    c=c->next;
                                }
                            }
                        }
                    }
                } 
                if(tW>0.0001f){ 
                    VectorMA(fC,1/tW,tC,fC); fW+=1; 
                    if (deluxeFloats) {
                        if (tDW>0.0001f && VectorLength(tD)>0.001f) {
                            vec3_t nD; VectorNormalize(tD,nD); VectorAdd(fD,nD,fD);
                        } else {
                            VectorAdd(fD,pool[i].dir,fD);
                        }
                    }
                    if (normalFloats) {
                        if (tDW>0.0001f && VectorLength(tN)>0.001f) {
                            vec3_t nN; VectorNormalize(tN,nN); VectorAdd(fN,nN,fN);
                        } else {
                            VectorAdd(fN,pool[i].nrm,fN);
                        }
                    }
                    fDW+=1;
                }
            } 
            if(fW>0.0001f) {
                VectorScale(fC,1/fW,&lightFloats[p*3]);
                if (deluxeFloats) {
                    if (fDW>0.0001f && VectorLength(fD)>0.001f) {
                        VectorNormalize(fD,&deluxeFloats[p*3]);
                    }
                }
                if (normalFloats) {
                    if (fDW>0.0001f && VectorLength(fN)>0.001f) {
                        VectorNormalize(fN,&normalFloats[p*3]);
                    }
                }
            }
        }
        if(pass<aaP+smP-1) {
            for(int i=0;i<nP;i++){ 
                int p=cP[i].pixelIndex; 
                VectorCopy(&lightFloats[p*3],pool[i].color); 
                if (deluxeFloats) VectorCopy(&deluxeFloats[p*3],pool[i].dir);
                if (normalFloats) VectorCopy(&normalFloats[p*3],pool[i].nrm);
            }
        }
    }
    Q_Free(pool);
    Q_Free(fG);
    Q_Free(cP);
    Q_Free(pointSurf);
}


// Saturation Ramp Hardcoded Constants
#define SATRAMP_FILMIC_TOE_K        0.05f   // Toe roll-off constant for Filmic ramp
#define SATRAMP_FILMIC_NORM_SCALE   1.05f   // Normalization multiplier so white reaches 1.0
#define SATRAMP_POWER_GAMMA         3.0f    // Inverted cubic exponent for Power ramp

static inline void ApplySaturationToVector(float *rgb, float sat, satRamp_t ramp) {
    if (sat < 1.0f) {
        ramp = SATRAMP_OFF; // Ramps are designed to protect shadows when boosting; ignore them for desaturation.
    }
    float lum = rgb[0] * 0.2126f + rgb[1] * 0.7152f + rgb[2] * 0.0722f;
    // Normalize luminance relative to the map's peak intensity (so ramps scale across the entire HDR range)
    float maxLum = maxLightIntensity > 1.0f ? maxLightIntensity : 1.0f;
    float clampLum = lum / maxLum;
    
    if (clampLum < 0.0f) clampLum = 0.0f;
    if (clampLum > 1.0f) clampLum = 1.0f;

    float lumaFactor = 1.0f;
    switch (ramp) {
    case SATRAMP_FILMIC:
        lumaFactor = (clampLum * SATRAMP_FILMIC_NORM_SCALE) / (clampLum + SATRAMP_FILMIC_TOE_K);
        break;
    case SATRAMP_POWER:
        {
            float inv = 1.0f - clampLum;
            lumaFactor = 1.0f - (inv * inv * inv); // gamma 3.0
        }
        break;
    case SATRAMP_HALF_POWER:
        {
            float inv = 1.0f - clampLum;
            float powerCurve = 1.0f - (inv * inv * inv);
            lumaFactor = 0.25f + 0.5f * powerCurve; // 50/50 mix of final raw + final power
        }
        break;
    case SATRAMP_MIDTONE:
        {
            float diff = 2.0f * clampLum - 1.0f;
            diff = diff * diff; // diff squared
            lumaFactor = 1.0f - (diff * diff); // power of 4 wide bell
        }
        break;
    case SATRAMP_OFF:
    default:
        lumaFactor = 1.0f;
        break;
    }

    float boost = sat - 1.0f;
    if (ramp != SATRAMP_OFF) {
        boost *= 2.0f; // Compensation factor: ramps suppress saturation in shadows, so double the peak boost
    }

    float effectiveSat = 1.0f + boost * lumaFactor;
    if (effectiveSat < 0.0f) effectiveSat = 0.0f;
    for (int i = 0; i < 3; i++) {
        rgb[i] = lum + effectiveSat * (rgb[i] - lum);
        if (rgb[i] < 0.0f) rgb[i] = 0.0f;
    }
}


/* ===== Lightgrid Post-Processing ======================================== */
#define USE_GOLDILOCKS 0

static void ApplyGridAmbientBias(void) {
    if (lightgridAmbientBias <= 0.0001f || (lightgridAmbientBias >= 0.9999f && lightgridAmbientBias <= 1.0001f)) return;
    
    float maxIntensity = 255.0f * game->hdr8BitScale;
    float bias = lightgridAmbientBias;
    qboolean useCurve = qfalse;
    
    if (bias > 1.0f) {
        bias *= 5.0f;
        useCurve = qtrue;
    }
    
    _printf("  Applying lightgrid ambient bias (multiplier %f, maxIntensity %f, curve %s)...\n", bias, maxIntensity, useCurve ? "on" : "off");
    
    #pragma omp parallel for schedule(static)
    for (int i = 0; i < numGridPoints; i++) {
        float length = VectorLength(gridData32[i].ambient[0]);
        if (length > 0.001f) {
            float scaled_length = length * bias;
            float new_length = scaled_length;
            
            if (useCurve) {
#if USE_GOLDILOCKS
                float ratio = scaled_length / maxIntensity;
                new_length = maxIntensity * (ratio / sqrtf(1.0f + ratio * ratio));
#else
                new_length = maxIntensity * (1.0f - expf(-scaled_length / maxIntensity));
#endif
            }
            
            float scale = new_length / length;
            VectorScale(gridData32[i].ambient[0], scale, gridData32[i].ambient[0]);
        }
    }
}

static void ApplyGridDirectBias(void) {
    if (lightgridDirectBias <= 0.0001f || (lightgridDirectBias >= 0.9999f && lightgridDirectBias <= 1.0001f)) return;
    
    float maxIntensity = 255.0f * game->hdr8BitScale;
    float bias = lightgridDirectBias;
    qboolean useCurve = qfalse;
    
    if (bias > 1.0f) {
        bias *= 5.0f;
        useCurve = qtrue;
    }
    
    _printf("  Applying lightgrid direct bias (multiplier %f, maxIntensity %f, curve %s)...\n", bias, maxIntensity, useCurve ? "on" : "off");
    
    #pragma omp parallel for schedule(static)
    for (int i = 0; i < numGridPoints; i++) {
        float length = VectorLength(gridData32[i].directed[0]);
        if (length > 0.001f) {
            float scaled_length = length * bias;
            float new_length = scaled_length;
            
            if (useCurve) {
#if USE_GOLDILOCKS
                float ratio = scaled_length / maxIntensity;
                new_length = maxIntensity * (ratio / sqrtf(1.0f + ratio * ratio));
#else
                new_length = maxIntensity * (1.0f - expf(-scaled_length / maxIntensity));
#endif
            }
            
            float scale = new_length / length;
            VectorScale(gridData32[i].directed[0], scale, gridData32[i].directed[0]);
        }
    }
}

/*
================
TicketConsumeSmoothVisTickets

Ticket wavefront (Phase 7, Stage 3): consume grid-smoothing visibility
tickets (round t) in generation order. A clear ray (hitFraction > 0.999f,
the identical expression the old per-neighbor loop used) marks the
candidate slot visible; the notVisible count is decremented only on the
0->1 transition (a slot is revisited across rounds' consumes, but two
tickets cannot clear the same slot within one round). Blocked rays count
only. No rejection path exists. Runs on the point's own thread — the vis
array and counter are per-point state; only the global counters are
atomic.
================
*/
typedef struct {
    int ni;      // neighbor grid index
    float w;     // fold weight (trace-independent, precomputed at the cull scan)
    float dirW;  // direct-only: w * lum (ambient leaves it 0)
} smoothCand_t;

static void TicketConsumeSmoothVisTickets(lightTicket_t *tickets, int n, byte *vis, int *notVisible)
{
    int i;
    long long contributed = 0, blocked = 0;

    for (i = 0; i < n; i++)
    {
        lightTicket_t *t = &tickets[i];

        if (t->trace.hitFraction > 0.999f)
        {
            if (!vis[t->texelIdx])
            {
                vis[t->texelIdx] = 1;
                (*notVisible)--;
            }
            contributed++;
        }
        else
        {
            blocked++;
        }
    }

    #pragma omp atomic
    c_ticketsContributed += contributed;
    #pragma omp atomic
    c_ticketsBlocked += blocked;
}
static void SmoothGridAmbient(void) {
    if (lightgridSmoothAmbient <= 0.0f || lightgridSmoothAmbientPasses <= 0) return;
    
    float effectiveRadius = lightgridSmoothAmbient;
    float minDim = gridSize[0] * 2.0f;
    if (effectiveRadius < minDim) effectiveRadius = minDim;
    
    _printf("  Smoothing lightgrid ambient (radius %f, passes %d)...\n", effectiveRadius, lightgridSmoothAmbientPasses);
    
    vec3_t *smoothed = Q_Alloc(numGridPoints * sizeof(vec3_t));
    
    int rx = (int)ceil(effectiveRadius / gridSize[0]);
    int ry = (int)ceil(effectiveRadius / gridSize[1]);
    int rz = (int)ceil(effectiveRadius / gridSize[2]);
    if (lightgridSmoothAmbient < gridSize[2]) rz = 0; // horizontal only
    
    for (int p = 0; p < lightgridSmoothAmbientPasses; p++) {
        #pragma omp parallel for schedule(dynamic, 1)
        for (int i = 0; i < numGridPoints; i++) {
            int z = i / (gridBounds[0] * gridBounds[1]);
            int mod = i - z * (gridBounds[0] * gridBounds[1]);
            int y = mod / gridBounds[0];
            int x = mod - y * gridBounds[0];
            
            vec3_t origin;
            VectorCopy(&gridResolvedOrigins[i * 3], origin);

            if (gridInvalidMask[i] & GRID_FLAG_INVALID) {
                // fully buried: no light to smooth (sentinel/dilation own it)
                VectorCopy(gridData32[i].ambient[0], smoothed[i]);
                continue;
            }
            
            traceWork_t tw;
            memset(&tw, 0, sizeof(tw));
            tw.ignoreSurface = -1;
            tw.isLightgrid = qtrue;
            tw.forceFrontOnly = qfalse;
            
            // Ticket wavefront (Phase 7): cull-only candidate scan in the
            // old scan order — every cull and the fold weight are trace-
            // independent, so precomputing them here and folding in
            // candidate order at finalize reproduces the old float sums
            // bit-exactly. Self (i == ni) is a candidate preset visible; it
            // never becomes a ticket. The 5-ray early-out becomes sweep
            // rounds: round t traces ray t for every not-yet-visible
            // candidate and the round boundary is the early-out decision
            // point, so the per-neighbor trace count is exactly the old one.
            vec3_t offsets[5] = {
                {0, 0, 0},
                {gridSize[0] * 0.45f, 0, 0},
                {-gridSize[0] * 0.45f, 0, 0},
                {0, gridSize[1] * 0.45f, 0},
                {0, -gridSize[1] * 0.45f, 0}
            };

            int maxCands = (2 * rx + 1) * (2 * ry + 1) * (2 * rz + 1);
            smoothCand_t *cands = Q_Alloc(maxCands * (sizeof(smoothCand_t) + 1));
            if (!cands) Error("SmoothGridAmbient: failed to allocate candidate scratch");
            byte *candVis = (byte *)(cands + maxCands);
            int numCands = 0;
            int notVisible = 0;

            for (int dz = -rz; dz <= rz; dz++) {
                int nz = z + dz;
                if (nz < 0 || nz >= gridBounds[2]) continue;
                for (int dy = -ry; dy <= ry; dy++) {
                    int ny = y + dy;
                    if (ny < 0 || ny >= gridBounds[1]) continue;
                    for (int dx = -rx; dx <= rx; dx++) {
                        int nx = x + dx;
                        if (nx < 0 || nx >= gridBounds[0]) continue;

                        int ni = (nz * gridBounds[1] + ny) * gridBounds[0] + nx;

                        vec3_t n_origin;
                        VectorCopy(&gridResolvedOrigins[ni * 3], n_origin);

                        vec3_t diff;
                        VectorSubtract(origin, n_origin, diff);
                        float dist = VectorLength(diff);
                        if (dist > effectiveRadius) continue;

                        if (gridInvalidMask[ni] & GRID_FLAG_INVALID) continue;

                        // candidate (old scan order); w is trace-independent
                        float w = 1.0f - (dist / effectiveRadius);
                        if (w < 0.0f) w = 0.0f;
                        cands[numCands].ni = ni;
                        cands[numCands].w = w;
                        cands[numCands].dirW = 0.0f;
                        if (i == ni) {
                            candVis[numCands] = 1; // self: visible without a trace
                        } else {
                            candVis[numCands] = 0;
                            notVisible++;
                        }
                        numCands++;
                    }
                }
            }

            lightTicketBatch_t batch;
            /* Capacity raised to TICKET_BATCH for flush efficiency
             * (see radiosity.c RADIOSITY_TICKET_BATCH note); the mid-round
             * consume is decision-neutral (audit §7.3.2) regardless of
             * flush timing. */
            TicketBatch_Init(&batch, TICKET_BATCH);

            for (int t = 0; t < 5 && notVisible > 0; t++) {
                int appended = 0;
                for (int s = 0; s < numCands; s++) {
                    if (candVis[s]) continue;
                    vec3_t n_origin;
                    VectorCopy(&gridResolvedOrigins[cands[s].ni * 3], n_origin);
                    vec3_t target;
                    VectorAdd(n_origin, offsets[t], target);

                    // flush-on-full; the mid-round consume marks slots that
                    // are already appended (decision-neutral — audit §7.3.2)
                    if (batch.count >= batch.capacity)
                    {
                        int fn = TicketBatch_FlushTraces(&batch, &tw);
                        TicketConsumeSmoothVisTickets(batch.tickets, fn, candVis, &notVisible);
                    }
                    {
                        lightTicket_t *slot = TicketBatch_AppendZeroed(&batch);
                        if (slot)
                        {
                            slot->light = NULL;
                            VectorCopy(origin, slot->origin);
                            VectorCopy(target, slot->end);
                            slot->testAll = qfalse;
                            slot->applyColorFilter = qfalse;
                            slot->normalValid = qtrue;
                            slot->texelIdx = s;
                            slot->ssIdx = 0;
                        }
                        else
                        {
                            #pragma omp atomic
                            c_ticketAppendWarnings++;
                        }
                    }
                    appended++;
                }
                if (appended)
                {
                    #pragma omp atomic
                    c_ticketGroups++;
                    int n = TicketBatch_FlushTraces(&batch, &tw);
                    TicketConsumeSmoothVisTickets(batch.tickets, n, candVis, &notVisible);
                }
            }
            TicketBatch_Free(&batch);

            // Finalize: fold in candidate order = old scan order (bit-exact).
            vec3_t accumAmb = {0,0,0};
            float totalWeight = 0.0f;
            for (int s = 0; s < numCands; s++) {
                if (!candVis[s]) continue;
                VectorMA(accumAmb, cands[s].w, gridData32[cands[s].ni].ambient[0], accumAmb);
                totalWeight += cands[s].w;
            }
            Q_Free(cands);

            if (totalWeight > 0.001f) {
                VectorScale(accumAmb, 1.0f / totalWeight, smoothed[i]);
            } else {
                VectorCopy(gridData32[i].ambient[0], smoothed[i]);
            }
        }
        
        #pragma omp parallel for schedule(static)
        for (int i = 0; i < numGridPoints; i++) {
            VectorCopy(smoothed[i], gridData32[i].ambient[0]);
        }
    }
    
    Q_Free(smoothed);
}

static void SmoothGridDirect(void) {
    if (lightgridSmoothDirect <= 0.0f || lightgridSmoothDirectPasses <= 0) return;
    
    float effectiveRadius = lightgridSmoothDirect;
    float minDim = gridSize[0] * 2.0f;
    if (effectiveRadius < minDim) effectiveRadius = minDim;
    
    float disc_thickness = effectiveRadius * 0.33f;
    if (disc_thickness < gridSize[0] * 0.6f) disc_thickness = gridSize[0] * 0.6f;
    if (disc_thickness > gridSize[2]) disc_thickness = gridSize[2];
    
    _printf("  Smoothing lightgrid direct (disc radius %f, thickness %f, passes %d)...\n", effectiveRadius, disc_thickness, lightgridSmoothDirectPasses);
    
    vec3_t *smoothedDirColor = Q_Alloc(numGridPoints * sizeof(vec3_t));
    vec3_t *smoothedDirVector = Q_Alloc(numGridPoints * sizeof(vec3_t));
    
    int rx = (int)ceil(effectiveRadius / gridSize[0]);
    int ry = (int)ceil(effectiveRadius / gridSize[1]);
    int rz = (int)ceil(effectiveRadius / gridSize[2]);
    if (rz < 1) rz = 1;
    
    for (int p = 0; p < lightgridSmoothDirectPasses; p++) {
        #pragma omp parallel for schedule(dynamic, 1)
        for (int i = 0; i < numGridPoints; i++) {
            int z = i / (gridBounds[0] * gridBounds[1]);
            int mod = i - z * (gridBounds[0] * gridBounds[1]);
            int y = mod / gridBounds[0];
            int x = mod - y * gridBounds[0];
            
            vec3_t origin;
            VectorCopy(&gridResolvedOrigins[i * 3], origin);

            if (gridInvalidMask[i] & GRID_FLAG_INVALID) {
                // fully buried: no light to smooth (sentinel/dilation own it)
                VectorCopy(gridData32[i].directed[0], smoothedDirColor[i]);
                VectorCopy(gridData32[i].dir, smoothedDirVector[i]);
                continue;
            }
            
            traceWork_t tw;
            memset(&tw, 0, sizeof(tw));
            tw.ignoreSurface = -1;
            tw.isLightgrid = qtrue;
            tw.forceFrontOnly = qfalse;
            
            // Ticket wavefront (Phase 7): same sweep-round design as
            // SmoothGridAmbient (see the comment there). The cull scan runs
            // in the old order (lum -> depth -> lateral -> INVALID); self is
            // a candidate ONLY if it passes the lum cull (the old code
            // checks lum BEFORE the i == ni shortcut). NOTE: the fold uses
            // the RAW gridData32[ni].dir — the normalized n_dir is used only
            // for the depth cull. Do not re-normalize at finalize.
            vec3_t offsets[5] = {
                {0, 0, 0},
                {gridSize[0] * 0.45f, 0, 0},
                {-gridSize[0] * 0.45f, 0, 0},
                {0, gridSize[1] * 0.45f, 0},
                {0, -gridSize[1] * 0.45f, 0}
            };

            int maxCands = (2 * rx + 1) * (2 * ry + 1) * (2 * rz + 1);
            smoothCand_t *cands = Q_Alloc(maxCands * (sizeof(smoothCand_t) + 1));
            if (!cands) Error("SmoothGridDirect: failed to allocate candidate scratch");
            byte *candVis = (byte *)(cands + maxCands);
            int numCands = 0;
            int notVisible = 0;

            for (int dz = -rz; dz <= rz; dz++) {
                int nz = z + dz;
                if (nz < 0 || nz >= gridBounds[2]) continue;
                for (int dy = -ry; dy <= ry; dy++) {
                    int ny = y + dy;
                    if (ny < 0 || ny >= gridBounds[1]) continue;
                    for (int dx = -rx; dx <= rx; dx++) {
                        int nx = x + dx;
                        if (nx < 0 || nx >= gridBounds[0]) continue;

                        int ni = (nz * gridBounds[1] + ny) * gridBounds[0] + nx;

                        float lum = gridData32[ni].directed[0][0] * 0.299f + gridData32[ni].directed[0][1] * 0.587f + gridData32[ni].directed[0][2] * 0.114f;
                        if (lum < 0.001f) continue;

                        vec3_t n_origin;
                        VectorCopy(&gridResolvedOrigins[ni * 3], n_origin);

                        vec3_t diff;
                        VectorSubtract(origin, n_origin, diff);

                        vec3_t n_dir;
                        VectorCopy(gridData32[ni].dir, n_dir);
                        VectorNormalize(n_dir, n_dir);

                        float depth = DotProduct(diff, n_dir);
                        if (fabs(depth) > disc_thickness) continue;

                        vec3_t lateral_vec;
                        VectorMA(diff, -depth, n_dir, lateral_vec);
                        float lateral_dist = VectorLength(lateral_vec);

                        if (lateral_dist > effectiveRadius) continue;

                        if (gridInvalidMask[ni] & GRID_FLAG_INVALID) continue;

                        // candidate (old scan order); all weight math is
                        // trace-independent and precomputed here
                        float w_lateral = 1.0f - (lateral_dist / effectiveRadius);
                        float w_depth = 1.0f - (fabs(depth) / disc_thickness);
                        float w = w_lateral * w_depth;
                        if (w < 0.0f) w = 0.0f;
                        cands[numCands].ni = ni;
                        cands[numCands].w = w;
                        cands[numCands].dirW = w * lum;
                        if (i == ni) {
                            candVis[numCands] = 1; // self: visible without a trace
                        } else {
                            candVis[numCands] = 0;
                            notVisible++;
                        }
                        numCands++;
                    }
                }
            }

            lightTicketBatch_t batch;
            /* Capacity raised to TICKET_BATCH for flush efficiency
             * (see radiosity.c RADIOSITY_TICKET_BATCH note); the mid-round
             * consume is decision-neutral (audit §7.3.2) regardless of
             * flush timing. */
            TicketBatch_Init(&batch, TICKET_BATCH);

            for (int t = 0; t < 5 && notVisible > 0; t++) {
                int appended = 0;
                for (int s = 0; s < numCands; s++) {
                    if (candVis[s]) continue;
                    vec3_t n_origin;
                    VectorCopy(&gridResolvedOrigins[cands[s].ni * 3], n_origin);
                    vec3_t target;
                    VectorAdd(n_origin, offsets[t], target);

                    // flush-on-full; decision-neutral mid-round consume
                    if (batch.count >= batch.capacity)
                    {
                        int fn = TicketBatch_FlushTraces(&batch, &tw);
                        TicketConsumeSmoothVisTickets(batch.tickets, fn, candVis, &notVisible);
                    }
                    {
                        lightTicket_t *slot = TicketBatch_AppendZeroed(&batch);
                        if (slot)
                        {
                            slot->light = NULL;
                            VectorCopy(origin, slot->origin);
                            VectorCopy(target, slot->end);
                            slot->testAll = qfalse;
                            slot->applyColorFilter = qfalse;
                            slot->normalValid = qtrue;
                            slot->texelIdx = s;
                            slot->ssIdx = 0;
                        }
                        else
                        {
                            #pragma omp atomic
                            c_ticketAppendWarnings++;
                        }
                    }
                    appended++;
                }
                if (appended)
                {
                    #pragma omp atomic
                    c_ticketGroups++;
                    int n = TicketBatch_FlushTraces(&batch, &tw);
                    TicketConsumeSmoothVisTickets(batch.tickets, n, candVis, &notVisible);
                }
            }
            TicketBatch_Free(&batch);

            // Finalize: fold in candidate order = old scan order (bit-exact).
            // Accumulation uses the RAW gridData32[ni].dir (old :1489).
            vec3_t accumDirColor = {0,0,0};
            vec3_t accumDirVector = {0,0,0};
            float totalWeight = 0.0f;
            float totalDirWeight = 0.0f;
            for (int s = 0; s < numCands; s++) {
                if (!candVis[s]) continue;
                int ni = cands[s].ni;
                VectorMA(accumDirColor, cands[s].w, gridData32[ni].directed[0], accumDirColor);
                totalWeight += cands[s].w;
                VectorMA(accumDirVector, cands[s].dirW, gridData32[ni].dir, accumDirVector);
                totalDirWeight += cands[s].dirW;
            }
            Q_Free(cands);

            if (totalWeight > 0.001f) {
                VectorScale(accumDirColor, 1.0f / totalWeight, smoothedDirColor[i]);
            } else {
                VectorCopy(gridData32[i].directed[0], smoothedDirColor[i]);
            }

            if (totalDirWeight > 0.001f) {
                VectorNormalize(accumDirVector, smoothedDirVector[i]);
            } else {
                VectorCopy(gridData32[i].dir, smoothedDirVector[i]);
            }
        }
        
        #pragma omp parallel for schedule(static)
        for (int i = 0; i < numGridPoints; i++) {
            VectorCopy(smoothedDirColor[i], gridData32[i].directed[0]);
            VectorCopy(smoothedDirVector[i], gridData32[i].dir);
        }
    }
    
    Q_Free(smoothedDirColor);
    Q_Free(smoothedDirVector);
}

static void ApplyGridClampMinAmbient(void) {
    if (lightgridClampMinAmbient <= 0.0f) return;
    float targetMinAmbient = (lightgridClampMinAmbient / 100.0f) * lightgridMaxDisplayIntensity;
    _printf("  Applying lightgrid min ambient (target %f)...\n", targetMinAmbient);

    vec3_t local_ambient_hue;
    VectorCopy(ambientColor, local_ambient_hue);
    float localHueLum = local_ambient_hue[0] * 0.299f + local_ambient_hue[1] * 0.587f + local_ambient_hue[2] * 0.114f;
    if (localHueLum > 0.001f) {
        VectorScale(local_ambient_hue, 1.0f / localHueLum, local_ambient_hue);
    } else {
        VectorSet(local_ambient_hue, 1.0f, 1.0f, 1.0f);
    }
    
    #pragma omp parallel for schedule(static)
    for (int i = 0; i < numGridPoints; i++) {
        float lumAmb = gridData32[i].ambient[0][0] * 0.299f + gridData32[i].ambient[0][1] * 0.587f + gridData32[i].ambient[0][2] * 0.114f;
        if (lumAmb < targetMinAmbient) {
            float missing = targetMinAmbient - lumAmb;
            vec3_t grid_hue;
            if (lumAmb > 0.001f) {
                VectorScale(gridData32[i].ambient[0], 1.0f / lumAmb, grid_hue);
            } else {
                VectorCopy(local_ambient_hue, grid_hue);
            }
            vec3_t mix_hue;
            mix_hue[0] = 0.50f * grid_hue[0] + 0.25f * local_ambient_hue[0] + 0.25f * 1.0f;
            mix_hue[1] = 0.50f * grid_hue[1] + 0.25f * local_ambient_hue[1] + 0.25f * 1.0f;
            mix_hue[2] = 0.50f * grid_hue[2] + 0.25f * local_ambient_hue[2] + 0.25f * 1.0f;
            
            gridData32[i].ambient[0][0] += mix_hue[0] * missing;
            gridData32[i].ambient[0][1] += mix_hue[1] * missing;
            gridData32[i].ambient[0][2] += mix_hue[2] * missing;
        }
    }
}

static void ApplyGridClampMaxAmbient(void) {
    if (lightgridClampMaxAmbient <= 0.0f) return;
    float maxAmbientAllowed = (lightgridClampMaxAmbient / 100.0f) * lightgridMaxDisplayIntensity;
    _printf("  Applying lightgrid max ambient (max allowed %f)...\n", maxAmbientAllowed);
    
    #pragma omp parallel for schedule(static)
    for (int i = 0; i < numGridPoints; i++) {
        float lumAmb = gridData32[i].ambient[0][0] * 0.299f + gridData32[i].ambient[0][1] * 0.587f + gridData32[i].ambient[0][2] * 0.114f;
        if (lumAmb > maxAmbientAllowed) {
            float scale = maxAmbientAllowed / lumAmb;
            VectorScale(gridData32[i].ambient[0], scale, gridData32[i].ambient[0]);
        }
    }
}

static void ApplyGridClampMaxDirect(void) {
    if (lightgridClampMaxDirect <= 0.0f) return;
    float maxDirectAllowed = (lightgridClampMaxDirect / 100.0f) * lightgridMaxDisplayIntensity;
    _printf("  Applying lightgrid max direct (max allowed %f)...\n", maxDirectAllowed);

    #pragma omp parallel for schedule(static)
    for (int i = 0; i < numGridPoints; i++) {
        float lumDir = gridData32[i].directed[0][0] * 0.299f + gridData32[i].directed[0][1] * 0.587f + gridData32[i].directed[0][2] * 0.114f;
        if (lumDir > maxDirectAllowed) {
            float scale = maxDirectAllowed / lumDir;
            VectorScale(gridData32[i].directed[0], scale, gridData32[i].directed[0]);
        }
    }
}

/*
================
DilateGridInvalidCells

Legacy-engine compatibility mode: fill fully buried lightgrid cells (the
ones engines would otherwise blend as black) with the average of their
valid neighbors, so trilinear sampling near walls pulls in meaningful
light instead of darkness. Runs last, after every other grid filter, so
the borrowed values match the final neighboring ones.

The GRID_FLAG_INVALID bit is deliberately NOT cleared. Dilated cells stay
flagged, which guarantees a single fill layer (a filled cell never becomes
a donor). In FBSP version 2 the sentinel is structural, so the pass is
skipped entirely (CompressGrid writes 0xFFFF for those cells and the
filled data is never written); in version 1 the filled values become
ordinary palette entries. Profile-gated only.
================
*/
static void DilateGridInvalidCells(void) {
    if (!game->lightgridDilation)
        return;
    if (game->bspVersion == FBSP_VERSION_2)
        return; // v2: the sentinel owns buried cells; filled data is never written
    if (!gridData32 || !gridInvalidMask || numGridPoints <= 0)
        return;

    _printf("  Dilating invalid lightgrid cells with neighbor light...\n");

    #pragma omp parallel for schedule(static)
    for (int i = 0; i < numGridPoints; i++) {
        if (!(gridInvalidMask[i] & GRID_FLAG_INVALID))
            continue;

        int z = i / (gridBounds[0] * gridBounds[1]);
        int mod = i - z * (gridBounds[0] * gridBounds[1]);
        int y = mod / gridBounds[0];
        int x = mod - y * gridBounds[0];

        vec3_t ambSum = {0, 0, 0};
        vec3_t directedSum = {0, 0, 0};
        vec3_t dirVecSum = {0, 0, 0};
        int donors = 0;

        for (int dz = -1; dz <= 1; dz++) {
            int nz = z + dz;
            if (nz < 0 || nz >= gridBounds[2]) continue;
            for (int dy = -1; dy <= 1; dy++) {
                int ny = y + dy;
                if (ny < 0 || ny >= gridBounds[1]) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    int nx = x + dx;
                    if (nx < 0 || nx >= gridBounds[0]) continue;
                    if (dx == 0 && dy == 0 && dz == 0) continue;

                    int ni = (nz * gridBounds[1] + ny) * gridBounds[0] + nx;
                    if (gridInvalidMask[ni] & GRID_FLAG_INVALID)
                        continue; // dilated cells never donate

                    VectorAdd(ambSum, gridData32[ni].ambient[0], ambSum);
                    VectorAdd(directedSum, gridData32[ni].directed[0], directedSum);
                    VectorAdd(dirVecSum, gridData32[ni].dir, dirVecSum);
                    donors++;
                }
            }
        }

        if (donors == 0)
            continue; // deep interior: never sampled by a legitimate probe

        float inv = 1.0f / (float)donors;
        VectorScale(ambSum, inv, gridData32[i].ambient[0]);
        VectorScale(directedSum, inv, gridData32[i].directed[0]);

        // Average the donor directions; fall back to straight-down if the
        // vectors cancel out (matching the TraceGrid seed direction).
        VectorScale(dirVecSum, inv, gridData32[i].dir);
        if (VectorNormalize(gridData32[i].dir, gridData32[i].dir) == 0.0f)
            VectorSet(gridData32[i].dir, 0.0f, 0.0f, -1.0f);

        // Canonical single-style set so legacy engines see a well-formed cell.
        gridData32[i].styles[0] = 0;
        gridData32[i].styles[1] = 0xff;
        gridData32[i].styles[2] = 0xff;
        gridData32[i].styles[3] = 0xff;
    }
}

/* ======================================================================== */

void PostProcessLightmaps(void) {
    ScanLightmapIntensity();
    lightmapAA=game->antialiasingPasses; lightmapSmoothRadius=game->defaultSmoothRadius; lightmapSmoothPasses=game->defaultSmoothPasses;
    _printf("--- Post Processing ---\n"); BuildPlanarSurfaceIndex(); double start=I_FloatTime();
    if (useOpenCL) {
        GpuLightmapState_Upload();
        if(!useOpenCL) goto fallback;
        AntiAliasLightmapsGPU(lightmapAA);
        if(lightmapSmoothPasses>0){
            _printf("  Smoothing surfaces (%d passes): ", lightmapSmoothPasses);
            for(int i=1;i<=lightmapSmoothPasses;i++){ _printf("%d ",i); SmoothLightmapsGPU(); }
            _printf("Done\n");
        }
        GpuLightmapState_Download(); GpuLightmapState_Free();
    } else {
    fallback:
        if(FILTER_UPSCALE) {
            _printf("  High-Fidelity Filtering: "); int prg=0;
            size_t bytes = (size_t)numLightBytes * 4;
            float *tF = Q_Alloc(bytes);
            if (tF) memcpy(tF, lightFloats, bytes);
            #pragma omp parallel for schedule(dynamic,1)
            for(int s=0;s<numPlanarSurfaces;s++) {
                float r = planarSurfaces[s].smoothingRadius;
                if (r > 0.0f) {
                    FilterPlanarSurfaceHighFidelityCPU(s, r, tF ? tF : lightFloats, lightmapAA, lightmapSmoothPasses);
                }
                int c;
                #pragma omp atomic capture
                c=++prg;
                if(numPlanarSurfaces>=10 && (c*10/numPlanarSurfaces > (c-1)*10/numPlanarSurfaces)) { ThreadLock(); _printf("."); ThreadUnlock(); }
            }
            if (tF) Q_Free(tF);
            _printf("Done\n");
        }
    }

    
    if (lightmapAA>0 || lightmapSmoothPasses>0) {
        _printf("  Volumetric Filtering: "); 
        size_t bytes = (size_t)numLightBytes * 4;
        float *tF=Q_Alloc(bytes);
        memcpy(tF,lightFloats,bytes); int prg=0;

        // Build groups of triangle soup surfaces
        byte *visited = calloc(numDrawSurfaces, 1);
        int numGroups = 0;
        trisoupGroup_t *groups = Q_Alloc(numDrawSurfaces * sizeof(trisoupGroup_t));

        for (int s = 0; s < numDrawSurfaces; s++) {
            if (visited[s]) continue;
            dsurface_t *ds = &drawSurfaces[s];
            if (ds->lightmapNum[0] < 0 || ds->surfaceType != MST_TRIANGLE_SOUP) continue;
            float r = localSurfaces[s].smoothingRadius;
            if (r <= 0.0f) continue;

            visited[s] = 1;
            int *members = Q_Alloc(numDrawSurfaces * sizeof(int));
            int numMembers = 0;
            members[numMembers++] = s;
            float maxR = r;

            if (localSurfaces[s].smoothgroup[0]) {
                for (int j = s + 1; j < numDrawSurfaces; j++) {
                    if (visited[j]) continue;
                    dsurface_t *dsJ = &drawSurfaces[j];
                    if (dsJ->lightmapNum[0] < 0 || dsJ->surfaceType != MST_TRIANGLE_SOUP) continue;
                    if (localSurfaces[j].smoothingRadius <= 0.0f) continue;
                    if (localSurfaces[j].doublesideBack != localSurfaces[s].doublesideBack) continue;

                    if (localSurfaces[j].smoothgroup[0] && !Q_stricmp(localSurfaces[s].smoothgroup, localSurfaces[j].smoothgroup)) {
                        visited[j] = 1;
                        members[numMembers++] = j;
                        if (localSurfaces[j].smoothingRadius > maxR)
                            maxR = localSurfaces[j].smoothingRadius;
                    }
                }
            }

            groups[numGroups].surfIndices = members;
            groups[numGroups].numSurfaces = numMembers;
            groups[numGroups].maxRadius = maxR;
            numGroups++;
        }
        free(visited);

        if(useOpenCL) {
            cl_int err; cl_program prog=BuildOpenCLProgram("trisoup_filter.cl", "");
            if (prog) {
                cl_kernel dK=clCreateKernel(prog,"trisoup_density",&err);
                cl_kernel fK=clCreateKernel(prog,"trisoup_filter",&err);
                if (dK && fK) {
                    for(int g=0; g<numGroups; g++){
                        ProcessTrisoupVolumetricGPU(groups[g].surfIndices, groups[g].numSurfaces, groups[g].maxRadius, tF, lightmapAA, lightmapSmoothPasses, dK, fK);
                        int c=++prg; if(numGroups>=10 && (c*10/numGroups > (c-1)*10/numGroups)) { ThreadLock(); _printf("."); ThreadUnlock(); }
                    }
                }
                if (fK) clReleaseKernel(fK);
                if (dK) clReleaseKernel(dK);
                clReleaseProgram(prog);
            }
        } else {
            #pragma omp parallel for schedule(dynamic,1)
            for(int g=0; g<numGroups; g++){
                ProcessTrisoupVolumetricCPU(groups[g].surfIndices, groups[g].numSurfaces, groups[g].maxRadius, tF, lightmapAA, lightmapSmoothPasses);
                int c;
                #pragma omp atomic capture
                c=++prg;
                if(numGroups>=10 && (c*10/numGroups > (c-1)*10/numGroups)) { ThreadLock(); _printf("."); ThreadUnlock(); }
            }
        }

        for (int g = 0; g < numGroups; g++) {
            Q_Free(groups[g].surfIndices);
        }
        Q_Free(groups);
        Q_Free(tF); _printf("Done\n");
    }


    if (gridData32) {
        ApplyGridAmbientBias();
        ApplyGridDirectBias();
        ApplyGridClampMinAmbient();
        SmoothGridAmbient();
        SmoothGridDirect();
        ApplyGridClampMaxAmbient();
        ApplyGridClampMaxDirect();
        DilateGridInvalidCells();
    }

    if (game->saturation != 1.0f) {
        const char *rampStr = "off";
        if (game->saturationRamp == SATRAMP_FILMIC) rampStr = "filmic";
        else if (game->saturationRamp == SATRAMP_POWER) rampStr = "power";
        else if (game->saturationRamp == SATRAMP_HALF_POWER) rampStr = "halfpower";
        else if (game->saturationRamp == SATRAMP_MIDTONE) rampStr = "midtone";

        _printf("  Applying saturation filter (%.2f, ramp: %s): ", game->saturation, rampStr);
        float sat = game->saturation;
        satRamp_t ramp = game->saturationRamp;

        // 1. Lightmaps
        int numPixels = numLightBytes / 3;
        #pragma omp parallel for schedule(static)
        for (int i = 0; i < numPixels; i++) {
            if (lightAlphaMask && !lightAlphaMask[i]) continue;
            ApplySaturationToVector(&lightFloats[i * 3], sat, ramp);
        }
        
        // 2. Vertex lighting
        if (internalDrawVerts) {
            #pragma omp parallel for schedule(static)
            for (int i = 0; i < numDrawVerts; i++) {
                for (int j = 0; j < 4; j++) {
                    ApplySaturationToVector(internalDrawVerts[i].color[j], sat, ramp);
                }
            }
        }
        
        // 3. Volumetric Lightgrid
        if (gridData32) {
            #define GRID_SATURATION_FRAC 0.35f
            // The grid's ambient component lives in a lower value range than the
            // lightmaps, so it holds its color much better; a full-strength
            // saturation boost oversaturates it.
            float gridAmbSat = (sat > 1.0f) ? 1.0f + (sat - 1.0f) * GRID_SATURATION_FRAC : sat;
            #pragma omp parallel for schedule(static)
            for (int i = 0; i < numGridPoints; i++) {
                for (int j = 0; j < 4; j++) {
                    ApplySaturationToVector(gridData32[i].ambient[j], gridAmbSat, ramp);
                    ApplySaturationToVector(gridData32[i].directed[j], sat, ramp);
                }
            }
        }
        _printf("Done\n");
    }

    _printf("  Total filtering time: %.2f seconds\n", I_FloatTime()-start); FreePlanarSurfaceIndex();
}
