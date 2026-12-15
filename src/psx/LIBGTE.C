#include "psx/libgte.h"
#include "psx/inline_c.h"
#include "psx/gtemac.h"
#include "psx/gtereg.h"

#include <stdio.h>
#include <math.h>
#include "PsyX/PsyX_render.h"

#include <assert.h>

#include "../gte/PsyX_GTE.h"
#include "../gte/rcossin_tbl.h"
#include "../gte/ratan_tbl.h"
#include "../gte/sqrt_tbl.h"

#define ONE_BITS			12
#define ONE					(1 << 12)
#define	FIXED(a)			((a) >> 12)

#ifndef MIN
#define MIN(a,b)	fst_min(a,b)
#endif

#ifndef MAX
#define MAX(a,b)	fst_max(a,b)
#endif

inline int fst_min(int a, int b)
{
	int diff = a - b;
	int dsgn = diff >> 31;
	return b + (diff & dsgn);
}

inline int fst_max(int a, int b)
{
	int diff = a - b;
	int dsgn = diff >> 31;
	return a - (diff & dsgn);
}

void InitGeom()
{
	C2_ZSF3 = 341;
	C2_ZSF4 = 256;
	C2_H = 1000;
	C2_DQA = -98;
	C2_DQB = 340;
	C2_OFX = 0;
	C2_OFY = 0;
}

void SetGeomOffset(int ofx, int ofy)
{
	C2_OFX = (ofx << 16);
	C2_OFY = (ofy << 16);
}

void SetGeomScreen(int h)
{
	C2_H = h;
}

void SetRotMatrix(MATRIX* m)
{
	gte_SetRotMatrix(m);
}

void SetLightMatrix(MATRIX* m)
{
	gte_SetLightMatrix(m);
}

void SetColorMatrix(MATRIX* m)
{
	gte_SetColorMatrix(m);
}

void SetTransMatrix(MATRIX* m)
{
	gte_SetTransMatrix(m);
}

#define MAX_NUM_MATRICES 20
int matrixLevel = 0;
MATRIX stack[MAX_NUM_MATRICES];//unk_410
MATRIX* currentMatrix = &stack[0];//unk_40C

void PushMatrix()
{
	if (matrixLevel < 20)
	{
		MATRIX* m = &stack[matrixLevel];//$t7

		gte_ReadRotMatrix(m);
		gte_sttr(m->t);

		currentMatrix++;
		matrixLevel++;
	}
	else
	{
		printf("Error: Can't push matrix,stack(max 20) is full!\n");
	}
}

void PopMatrix()
{
	if (matrixLevel > 0)
	{
		currentMatrix--;
		matrixLevel--;
		MATRIX* m = &stack[matrixLevel];//$t7

		gte_SetRotMatrix(m);
		gte_SetTransMatrix(m);
	}
	else
	{
		printf("Error: Can't pop matrix,stack is empty!\n");
	}
}

void RotTrans(SVECTOR* v0, VECTOR* v1, long* flag)
{
	gte_RotTrans(v0, v1, flag);
}

void RotTransSV(SVECTOR* v0, SVECTOR* v1, long* flag)
{
	gte_ldv0(v0);
	gte_rt();
	gte_stsv(v1);
	gte_stflg(flag);
}

int RotTransPers(SVECTOR* v0, int* sxy, long* p, long* flag)
{
	int sz;
	gte_RotTransPers(v0, sxy, p, flag, &sz);

	return sz;
}

int RotTransPers3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, long* sxy0, long* sxy1, long* sxy2, long* p, long* flag)
{
	int sz;
	gte_RotTransPers3(v0, v1, v2, sxy0, sxy1, sxy2, p, flag, &sz);

	return sz;
}

int RotTransPers4(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, long* sxy0, long* sxy1, long* sxy2, long* sxy3, long* p, long* flag)
{
	int _flag;
	int sz;

	gte_ldv3(v0, v1, v2);
	gte_rtpt();

	gte_stsxy3(sxy0, sxy1, sxy2);

	gte_stflg(&_flag);

	gte_ldv0(v3);
	gte_rtps();

	gte_stsxy(sxy3);
	gte_stflg(flag);
	gte_stdp(p);

	*flag |= _flag;
	gte_stszotz(&sz);

	return sz;
}

void NormalColor(SVECTOR* v0, CVECTOR* v1)
{
	gte_NormalColor(v0, v1);
}

void NormalColor3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, CVECTOR* v3, CVECTOR* v4, CVECTOR* v5)
{
	gte_NormalColor3(v0, v1, v2, v3, v4, v5);
}

void NormalColorDpq(SVECTOR* v0, CVECTOR* v1, int p, CVECTOR* v2)
{
	gte_NormalColorDpq(v0, v1, p, v2);
}

void NormalColorCol(SVECTOR* v0, CVECTOR* v1, CVECTOR* v2)
{
	gte_NormalColorCol(v0, v1, v2);
}

void NormalColorCol3(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, CVECTOR* v3, CVECTOR* v4, CVECTOR* v5, CVECTOR* v6)
{
	gte_NormalColorCol3(v0,v1,v2,v3,v4,v5,v6);
}

void DpqColor(CVECTOR* v0, int p, CVECTOR* v1)
{
	gte_DpqColor(v0, &p, v1);
}

void ColorDpq(VECTOR* v0, CVECTOR* v1, int p, CVECTOR* v2)
{
	gte_ColorDpq(v0, v1, p, v2);
}

void ColorCol(VECTOR* v0, CVECTOR* v1, CVECTOR* v2)
{
	gte_ColorCol(v0, v1, v2);
}

int NormalClip(int sxy0, int sxy1, int sxy2)
{
	int opz;

	gte_NormalClip(sxy0, sxy1, sxy2, &opz);
	
	return opz;
}

void LocalLight(SVECTOR* v0, VECTOR* v1)
{
	gte_LocalLight(v0, v1);
}

int RotAverageNclip4(SVECTOR* v0, SVECTOR* v1, SVECTOR* v2, SVECTOR* v3, long* sxy0, long* sxy1, long* sxy2, long* sxy3, long* p, long* otz, long* flag)
{
	gte_ldv3(v0, v1, v2);
	gte_rtpt();
	gte_stflg(flag);

	gte_nclip();

	int opz;
	gte_stopz(&opz);

	if (opz > 0)
	{
		gte_stsxy3(sxy0, sxy1, sxy2);

		gte_ldv0(v3);

		gte_rtps();

		gte_stsxy(sxy3);
		gte_stdp(p);
		gte_stflg(flag);

		gte_avsz4();

		gte_stotz(otz);
	}

	return opz;
}

MATRIX* MulMatrix0(MATRIX* m0, MATRIX* m1, MATRIX* m2)
{
#if 1
	// correct Psy-Q implementation
	SVECTOR v0, r0, r1, r2;

	gte_SetRotMatrix(m0);

	v0.vx = m1->m[0][0];
	v0.vy = m1->m[1][0];
	v0.vz = m1->m[2][0];

	gte_ldv0(&v0);
	gte_rtv0();
	gte_stsv(&r0);

	v0.vx = m1->m[0][1];
	v0.vy = m1->m[1][1];
	v0.vz = m1->m[2][1];

	gte_ldv0(&v0);
	gte_rtv0();
	gte_stsv(&r1);

	v0.vx = m1->m[0][2];
	v0.vy = m1->m[1][2];
	v0.vz = m1->m[2][2];

	gte_ldv0(&v0);
	gte_rtv0();
	gte_stsv(&r2);

	m2->m[0][0] = r0.vx;
	m2->m[0][1] = r1.vx;
	m2->m[0][2] = r2.vx;

	m2->m[1][0] = r0.vy;
	m2->m[1][1] = r1.vy;
	m2->m[1][2] = r2.vy;

	m2->m[2][0] = r0.vz;
	m2->m[2][1] = r1.vz;
	m2->m[2][2] = r2.vz;

#else
	/* これでもm0==m2の時ヤバイ */
	int vx, vy, vz;
	MATRIX tmp;
	/* のでm0をtmpにコピー */
	if (m0 == m2) {
		tmp = *m0; m0 = &tmp;
	}

	vx = m1->m[0][0];
	vy = m1->m[1][0];
	vz = m1->m[2][0];
	m2->m[0][0] = FIXED(m0->m[0][0] * vx + m0->m[0][1] * vy + m0->m[0][2] * vz);
	m2->m[1][0] = FIXED(m0->m[1][0] * vx + m0->m[1][1] * vy + m0->m[1][2] * vz);
	m2->m[2][0] = FIXED(m0->m[2][0] * vx + m0->m[2][1] * vy + m0->m[2][2] * vz);
	vx = m1->m[0][1];
	vy = m1->m[1][1];
	vz = m1->m[2][1];
	m2->m[0][1] = FIXED(m0->m[0][0] * vx + m0->m[0][1] * vy + m0->m[0][2] * vz);
	m2->m[1][1] = FIXED(m0->m[1][0] * vx + m0->m[1][1] * vy + m0->m[1][2] * vz);
	m2->m[2][1] = FIXED(m0->m[2][0] * vx + m0->m[2][1] * vy + m0->m[2][2] * vz);
	vx = m1->m[0][2];
	vy = m1->m[1][2];
	vz = m1->m[2][2];
	m2->m[0][2] = FIXED(m0->m[0][0] * vx + m0->m[0][1] * vy + m0->m[0][2] * vz);
	m2->m[1][2] = FIXED(m0->m[1][0] * vx + m0->m[1][1] * vy + m0->m[1][2] * vz);
	m2->m[2][2] = FIXED(m0->m[2][0] * vx + m0->m[2][1] * vy + m0->m[2][2] * vz);
#endif

	return m2;
}

MATRIX* MulMatrix(MATRIX* m0, MATRIX* m1)
{
	MATRIX tmp;
	gte_MulMatrix0(m0, m1, &tmp);

	*m0 = tmp;

	return m0;
}

MATRIX* MulMatrix2(MATRIX* m0, MATRIX* m1)
{
	// Same as MulMatrix but result goes to m1
	MATRIX tmp;
	gte_MulMatrix0(m0, m1, &tmp);

	*m1 = tmp;

	return m1;
}

MATRIX* MulRotMatrix(MATRIX* m0)
{
	// FIXME: might be wrong
	// as RTV0 can be insufficient
	gte_ldv0(&m0->m[0]);
	gte_rtv0();
	gte_stsv(&m0->m[0]);

	gte_ldv0(&m0->m[1]);
	gte_rtv0();
	gte_stsv(&m0->m[1]);

	gte_ldv0(&m0->m[2]);
	gte_rtv0();
	gte_stsv(&m0->m[2]);

	return m0;
}

MATRIX* SetMulMatrix(MATRIX* m0, MATRIX* m1)
{
	// rotation matrix = m0 * m1
	MATRIX tmp;
	MulMatrix0(m0, m1, &tmp);
	gte_SetRotMatrix(&tmp);

	return m0;
}

MATRIX* SetMulRotMatrix(MATRIX* m0)
{
	// rotation matrix = rotation matrix * m0
	MATRIX rot, tmp;
	gte_ReadRotMatrix(&rot);
	MulMatrix0(&rot, m0, &tmp);
	gte_SetRotMatrix(&tmp);

	return m0;
}

MATRIX* TransposeMatrix(MATRIX* m0, MATRIX* m1)
{
	// the 3x3 part only; m1 may be m0
	MATRIX tmp = *m0;

	for (int i = 0; i < 3; i++)
	{
		for (int j = 0; j < 3; j++)
			m1->m[i][j] = tmp.m[j][i];
	}

	return m1;
}

void SetBackColor(int rbk, int gbk, int bbk)
{
	gte_SetBackColor(rbk,gbk,bbk);
}

void SetFarColor(int rfc, int gfc, int bfc)
{
	gte_SetFarColor(rfc, gfc, bfc);
}

#define	APPLYMATRIX(m,v0,v1)	{\
	int vx = v0->vx;\
	int vy = v0->vy;\
	int vz = v0->vz;\
	v1->vx = FIXED(m->m[0][0]*vx + m->m[0][1]*vy + m->m[0][2]*vz );\
	v1->vy = FIXED(m->m[1][0]*vx + m->m[1][1]*vy + m->m[1][2]*vz );\
	v1->vz = FIXED(m->m[2][0]*vx + m->m[2][1]*vy + m->m[2][2]*vz );\
}

VECTOR* ApplyMatrix(MATRIX* m, SVECTOR* v0, VECTOR* v1)
{
#if 1
	// correct Psy-Q implementation
	gte_SetRotMatrix(m);
	gte_ldv0(v0);
	gte_rtv0();
	gte_stlvnl(v1);
#else
	APPLYMATRIX(m, v0, v1);
#endif
	return v1;
}

VECTOR* ApplyRotMatrix(SVECTOR* v0, VECTOR* v1)
{
#if 1
	// correct Psy-Q implementation
	gte_ldv0(v0);
	gte_rtv0();
	gte_stlvnl(v1);
#else
	MATRIX temp;
	gte_ReadRotMatrix(&temp);

	MATRIX* m = &temp;

	APPLYMATRIX(m, v0, v1);
#endif
	return v1;
}

VECTOR* ApplyRotMatrixLV(VECTOR* v0, VECTOR* v1)
{
#if 1
	// correct Psy-Q implementation
	VECTOR tmpHI;
	VECTOR tmpLO;

	tmpHI.vx = v0->vx;
	tmpHI.vy = v0->vy;
	tmpHI.vz = v0->vz;

	if (tmpHI.vx < 0)
	{
		tmpLO.vx = -(-tmpHI.vx >> 0xf);
		tmpHI.vx = -(-tmpHI.vx & 0x7fff);
	}
	else
	{
		tmpLO.vx = tmpHI.vx >> 0xf;
		tmpHI.vx = tmpHI.vx & 0x7fff;
	}

	if (tmpHI.vy < 0)
	{
		tmpLO.vy = -(-tmpHI.vy >> 0xf);
		tmpHI.vy = -(-tmpHI.vy & 0x7fff);
	}
	else
	{
		tmpLO.vy = tmpHI.vy >> 0xf;
		tmpHI.vy = tmpHI.vy & 0x7fff;
	}

	if (tmpHI.vz < 0)
	{
		tmpLO.vz = -(-tmpHI.vz >> 0xf);
		tmpHI.vz = -(-tmpHI.vz & 0x7fff);
	}
	else
	{
		tmpLO.vz = tmpHI.vz >> 0xf;
		tmpHI.vz = tmpHI.vz & 0x7fff;
	}

	gte_ldlvl(&tmpLO);
	gte_rtir_sf0();
	gte_stlvnl(&tmpLO);

	gte_ldlvl(&tmpHI);
	gte_rtir();

	if (tmpLO.vx < 0)
		tmpLO.vx *= 8;
	else
		tmpLO.vx <<= 3;

	if (tmpLO.vy < 0)
		tmpLO.vy *= 8;
	else
		tmpLO.vy <<= 3;

	if (tmpLO.vz < 0)
		tmpLO.vz *= 8;
	else
		tmpLO.vz <<= 3;

	gte_stlvnl(&tmpHI);

	v1->vx = tmpHI.vx + tmpLO.vx;
	v1->vy = tmpHI.vy + tmpLO.vy;
	v1->vz = tmpHI.vz + tmpLO.vz;
#else
	MATRIX temp;
	gte_ReadRotMatrix(&temp);

	MATRIX* m = &temp;

	APPLYMATRIX(m, v0, v1);
#endif
	return v1;
}

SVECTOR* ApplyMatrixSV(MATRIX* m, SVECTOR* v0, SVECTOR* v1)
{
#if 1
	// correct Psy-Q implementation
	gte_SetRotMatrix(m);
	gte_ldv0(v0);
	gte_rtv0();
	gte_stsv(v1);
#else
	APPLYMATRIX(m, v0, v1);
#endif
	return v1;
}

VECTOR* ApplyMatrixLV(MATRIX* m, VECTOR* v0, VECTOR* v1)
{
#if 1
	// correct Psy-Q implementation
	VECTOR tmpHI;
	VECTOR tmpLO;

	gte_SetRotMatrix(m);

	tmpHI.vx = v0->vx;
	tmpHI.vy = v0->vy;
	tmpHI.vz = v0->vz;

	if (tmpHI.vx < 0)
	{
		tmpLO.vx = -(-tmpHI.vx >> 0xf);
		tmpHI.vx = -(-tmpHI.vx & 0x7fff);
	}
	else
	{
		tmpLO.vx = tmpHI.vx >> 0xf;
		tmpHI.vx = tmpHI.vx & 0x7fff;
	}

	if (tmpHI.vy < 0)
	{
		tmpLO.vy = -(-tmpHI.vy >> 0xf);
		tmpHI.vy = -(-tmpHI.vy & 0x7fff);
	}
	else
	{
		tmpLO.vy = tmpHI.vy >> 0xf;
		tmpHI.vy = tmpHI.vy & 0x7fff;
	}

	if (tmpHI.vz < 0)
	{
		tmpLO.vz = -(-tmpHI.vz >> 0xf);
		tmpHI.vz = -(-tmpHI.vz & 0x7fff);
	}
	else
	{
		tmpLO.vz = tmpHI.vz >> 0xf;
		tmpHI.vz = tmpHI.vz & 0x7fff;
	}

	gte_ldlvl(&tmpLO);
	gte_rtir_sf0();
	gte_stlvnl(&tmpLO);

	gte_ldlvl(&tmpHI);
	gte_rtir();

	if (tmpLO.vx < 0)
		tmpLO.vx *= 8;
	else
		tmpLO.vx <<= 3;

	if (tmpLO.vy < 0)
		tmpLO.vy *= 8;
	else
		tmpLO.vy <<= 3;

	if (tmpLO.vz < 0)
		tmpLO.vz *= 8;
	else
		tmpLO.vz <<= 3;

	gte_stlvnl(&tmpHI);

	v1->vx = tmpHI.vx + tmpLO.vx;
	v1->vy = tmpHI.vy + tmpLO.vy;
	v1->vz = tmpHI.vz + tmpLO.vz;
#else
	APPLYMATRIX(m, v0, v1);
#endif
	return v1;
}

// The sine and cosine of a as the RotMatrix family has them: from
// rcossin_tbl, whose cosines are not rcos's (see rcossin_tbl.h), a negative
// angle by its opposite's.
static void rot_sincos(int a, int* s, int* c)
{
	uint i;

	if (a < 0)
	{
		i = (0U - (uint)a) & 0xfffU;
		*s = -rcossin_tbl[i * 2];
	}
	else
	{
		i = (uint)a & 0xfffU;
		*s = rcossin_tbl[i * 2];
	}
	*c = rcossin_tbl[i * 2 + 1];
}

MATRIX* RotMatrix(SVECTOR* r, MATRIX* m)
{
	// Psy-Q's, product for product: each one shifted down on its own,
	// negated before the shift where the library negates
	int c0, c1, c2;
	int s0, s1, s2;
	int t;

	rot_sincos(r->vx, &s0, &c0);
	rot_sincos(r->vy, &s1, &c1);
	rot_sincos(r->vz, &s2, &c2);

	m->m[0][2] = s1;
	m->m[1][2] = FIXED(-(c1 * s0));
	m->m[2][2] = FIXED(c1 * c0);
	m->m[0][0] = FIXED(c2 * c1);
	m->m[0][1] = FIXED(-(s2 * c1));

	t = FIXED(c2 * -s1);
	m->m[1][0] = FIXED(s2 * c0) - FIXED(t * s0);
	m->m[2][0] = FIXED(s2 * s0) + FIXED(t * c0);

	t = FIXED(s2 * -s1);
	m->m[1][1] = FIXED(c2 * c0) + FIXED(t * s0);
	m->m[2][1] = FIXED(c2 * s0) - FIXED(t * c0);

	return m;
}

MATRIX* RotMatrixYXZ(SVECTOR* r, MATRIX* m)
{
	// Psy-Q's
	int c0, c1, c2;
	int s0, s1, s2;
	int t;

	rot_sincos(r->vx, &s0, &c0);
	rot_sincos(r->vy, &s1, &c1);
	rot_sincos(r->vz, &s2, &c2);

	// Y-axis
	m->m[1][0] = FIXED(s2 * c0);
	m->m[1][1] = FIXED(c2 * c0);
	m->m[1][2] = -s0;

	// X-axis
	t = FIXED(s1 * s0);
	m->m[0][0] = FIXED(c1 * c2) + FIXED(t * s2);
	m->m[0][1] = FIXED(t * c2) - FIXED(c1 * s2);
	m->m[0][2] = FIXED(s1 * c0);

	// Z-axis
	t = FIXED(c1 * s0);
	m->m[2][1] = FIXED(s1 * s2) + FIXED(t * c2);
	m->m[2][0] = FIXED(t * s2) - FIXED(s1 * c2);
	m->m[2][2] = FIXED(c1 * c0);

	return m;
}

MATRIX* RotMatrixX(int r, MATRIX* m)
{
	// Psy-Q's
	int s0, c0;
	int t1, t2;

	rot_sincos(r, &s0, &c0);
	t1 = m->m[1][0];
	t2 = m->m[2][0];
	m->m[1][0] = FIXED(t1 * c0 - t2 * s0);
	m->m[2][0] = FIXED(t1 * s0 + t2 * c0);
	t1 = m->m[1][1];
	t2 = m->m[2][1];
	m->m[1][1] = FIXED(t1 * c0 - t2 * s0);
	m->m[2][1] = FIXED(t1 * s0 + t2 * c0);
	t1 = m->m[1][2];
	t2 = m->m[2][2];
	m->m[1][2] = FIXED(t1 * c0 - t2 * s0);
	m->m[2][2] = FIXED(t1 * s0 + t2 * c0);

	return m;
}

MATRIX* RotMatrixY(int r, MATRIX* m)
{
	// Psy-Q's
	int s0, c0;
	int t1, t2;

	rot_sincos(r, &s0, &c0);
	t1 = m->m[0][0];
	t2 = m->m[2][0];
	m->m[0][0] = FIXED(t1 * c0 + t2 * s0);
	m->m[2][0] = FIXED(-t1 * s0 + t2 * c0);
	t1 = m->m[0][1];
	t2 = m->m[2][1];
	m->m[0][1] = FIXED(t1 * c0 + t2 * s0);
	m->m[2][1] = FIXED(-t1 * s0 + t2 * c0);
	t1 = m->m[0][2];
	t2 = m->m[2][2];
	m->m[0][2] = FIXED(t1 * c0 + t2 * s0);
	m->m[2][2] = FIXED(-t1 * s0 + t2 * c0);

	return m;
}

MATRIX* RotMatrixZ(int r, MATRIX* m)
{
	// Psy-Q's
	int s0, c0;
	int t1, t2;

	rot_sincos(r, &s0, &c0);
	t1 = m->m[0][0];
	t2 = m->m[1][0];
	m->m[0][0] = FIXED(t1 * c0 - t2 * s0);
	m->m[1][0] = FIXED(t1 * s0 + t2 * c0);
	t1 = m->m[0][1];
	t2 = m->m[1][1];
	m->m[0][1] = FIXED(t1 * c0 - t2 * s0);
	m->m[1][1] = FIXED(t1 * s0 + t2 * c0);
	t1 = m->m[0][2];
	t2 = m->m[1][2];
	m->m[0][2] = FIXED(t1 * c0 - t2 * s0);
	m->m[1][2] = FIXED(t1 * s0 + t2 * c0);

	return m;
}

MATRIX* RotMatrixZYX_gte(SVECTOR* r, MATRIX* m)
{
#if 0
	// TODO: correct Psy-Q implementation
#else
	m->m[0][0] = 0x1000;
	m->m[0][1] = 0;
	m->m[0][2] = 0;

	m->m[1][0] = 0;
	m->m[1][1] = 0x1000;
	m->m[1][2] = 0;

	m->m[2][0] = 0;
	m->m[2][1] = 0;
	m->m[2][2] = 0x1000;

	RotMatrixX(r->vx, m);
	RotMatrixY(r->vy, m);
	RotMatrixZ(r->vz, m);
#endif
	return m;
}

MATRIX* CompMatrix(MATRIX* m0, MATRIX* m1, MATRIX* m2)
{
	// UNTESTED
	SVECTOR tmp;
	gte_MulMatrix0(m0, m1, m2);

	tmp.vx = m1->t[0];
	tmp.vy = m1->t[1];
	tmp.vz = m1->t[2];

	gte_ldv0(&tmp);
	gte_rtv0();
	gte_stlvnl(m2->t);

	m2->t[0] += m0->t[0];
	m2->t[1] += m0->t[1];
	m2->t[2] += m0->t[2];

	return m2;
}

MATRIX* CompMatrixLV(MATRIX* m0, MATRIX* m1, MATRIX* m2)
{
	// UNTESTED
	// correct Psy-Q implementation
	VECTOR tmpHI;
	VECTOR tmpLO;

	gte_MulMatrix0(m0, m1, m2);

	// next... same as ApplyMatrixLV
	tmpHI.vx = m1->t[0];
	tmpHI.vy = m1->t[1];
	tmpHI.vz = m1->t[2];

	if (tmpHI.vx < 0)
	{
		tmpLO.vx = -(-tmpHI.vx >> 0xf);
		tmpHI.vx = -(-tmpHI.vx & 0x7fff);
	}
	else 
	{
		tmpLO.vx = tmpHI.vx >> 0xf;
		tmpHI.vx = tmpHI.vx & 0x7fff;
	}

	if (tmpHI.vy < 0)
	{
		tmpLO.vy = -(-tmpHI.vy >> 0xf);
		tmpHI.vy = -(-tmpHI.vy & 0x7fff);
	}
	else 
	{
		tmpLO.vy = tmpHI.vy >> 0xf;
		tmpHI.vy = tmpHI.vy & 0x7fff;
	}

	if (tmpHI.vz < 0)
	{
		tmpLO.vz = -(-tmpHI.vz >> 0xf);
		tmpHI.vz = -(-tmpHI.vz & 0x7fff);
	}
	else
	{
		tmpLO.vz = tmpHI.vz >> 0xf;
		tmpHI.vz = tmpHI.vz & 0x7fff;
	}

	gte_ldlvl(&tmpLO);
	gte_rtir_sf0();
	gte_stlvnl(&tmpLO);

	gte_ldlvl(&tmpHI);
	gte_rtir();

	if (tmpLO.vx < 0)
		tmpLO.vx = tmpLO.vx * 8;
	else
		tmpLO.vx = tmpLO.vx << 3;

	if (tmpLO.vy < 0)
		tmpLO.vy = tmpLO.vy * 8;
	else
		tmpLO.vy = tmpLO.vy << 3;

	if (tmpLO.vz < 0)
		tmpLO.vz = tmpLO.vz * 8;
	else
		tmpLO.vz = tmpLO.vz << 3;

	gte_stlvnl(&tmpHI);

	m2->t[0] = tmpHI.vx + tmpLO.vx + m0->t[0];
	m2->t[1] = tmpHI.vy + tmpLO.vy + m0->t[1];
	m2->t[2] = tmpHI.vz + tmpLO.vz + m0->t[2];

	return m2;
}

MATRIX* TransMatrix(MATRIX* m, VECTOR* v)
{
	m->t[0] = v->vx;
	m->t[1] = v->vy;
	m->t[2] = v->vz;
	return m;
}

MATRIX* ScaleMatrix(MATRIX* m, VECTOR* v)
{
	m->m[0][0] = FIXED(m->m[0][0] * v->vx);
	m->m[0][1] = FIXED(m->m[0][1] * v->vx);
	m->m[0][2] = FIXED(m->m[0][2] * v->vx);
	m->m[1][0] = FIXED(m->m[1][0] * v->vy);
	m->m[1][1] = FIXED(m->m[1][1] * v->vy);
	m->m[1][2] = FIXED(m->m[1][2] * v->vy);
	m->m[2][0] = FIXED(m->m[2][0] * v->vz);
	m->m[2][1] = FIXED(m->m[2][1] * v->vz);
	m->m[2][2] = FIXED(m->m[2][2] * v->vz);
	return m;
}

void SetDQA(int iDQA)
{
	CTC2(*(uint*)&iDQA, 27);
}

void SetDQB(int iDQB)
{
	CTC2(*(uint*)&iDQB, 28);
}

void SetFogNear(int a, int h)
{
	//Error division by 0
	assert(h != 0);
	int depthQ = -(((a << 2) + a) << 6);
	assert(h != -1 && depthQ != 0x8000);
	SetDQA(depthQ / h);
	SetDQB(20971520);
}

void SetFogNearFar(int a, int b, int h)
{
	if (b - a < 100)
		return;

	assert((b - a));
	assert((b - a) != -1 && (-a * b) != 32768);
	assert((b - a));
	assert((b - a) != -1 && (b << 12) != 32768);
	assert(h != 0);
	assert(h != -1 && (((-a * b) / (b - a)) << 8) != 32768);

	int dqa = (-a * b / (b - a) << 8) / h;

	SetDQA(MAX(MIN(dqa, 32767), -32767));
	SetDQB((b << 12) / (b - a) << 12);
}

// libgte's sin over a whole turn from rsin_tbl's quarter.
static int sin_1(int a)
{
	if (a < 0x801)
		return a < 0x401 ? rsin_tbl[a] : rsin_tbl[0x800 - a];

	return a < 0xc01 ? -rsin_tbl[a - 0x800] : -rsin_tbl[0x1000 - a];
}

int rsin(int a)
{
	if (a < 0)
		return -sin_1((int)((0U - (uint)a) & 0xfffU));

	return sin_1(a & 0xfff);
}

int rcos(int a)
{
	a = (int)((a < 0 ? 0U - (uint)a : (uint)a) & 0xfffU);

	if (a < 0x801)
		return a < 0x401 ? rsin_tbl[0x400 - a] : -rsin_tbl[a - 0x400];

	return a < 0xc01 ? -rsin_tbl[0xc00 - a] : rsin_tbl[a - 0xc00];
}

int ratan2(int y, int x)
{
	// correct Psy-Q implementation
	int v;
	uint ang;
	int xlt0, ylt0;

	xlt0 = x < 0;
	ylt0 = y < 0;

	if (x == 0 && y == 0)
		return 0;

	if (x < 0)
		x = -x;

	if (y < 0)
		y = -y;

	if (y < x)
	{
		if (((uint)y & 0x7fe00000U) == 0)
			ang = (y << 10) / x;
		else
			ang = y / (x >> 10);

		v = ratan_tbl[ang];
	}
	else
	{
		if (((uint)x & 0x7fe00000U) == 0)
			ang = (x << 10) / y;
		else
			ang = x / (y >> 10);

		v = 1024 - ratan_tbl[ang];
	}

	if (xlt0)
		v = 2048 - v;

	if (ylt0)
		v = -v;

	return v;
}

// scales (x, y, z) to length ONE; returns the sum of the squares, in 32 bits
// libgte's vector_normal_core: the GTE squares the components (each taken
// as 16 bits, as the registers hold them) and sums them; the sum's leading
// zeros pick an entry of inv_sqrt_tbl and a shift, and the components are
// scaled by the one and shifted down by the other. Returns the sum of the
// squares. Whole numbers only, as on the console; the sums wrap as its do.
static int VectorNormal_xyz(int x, int y, int z, int* out)
{
	int ix = (short)x;
	int iy = (short)y;
	int iz = (short)z;
	int sq = (int)((uint)(ix * ix) + (uint)(iy * iy) + (uint)(iz * iz));
	int lz, shift, i, f;

	if (sq == 0)
	{
		// the console's scale then comes from before the table, but scales 0
		out[0] = out[1] = out[2] = 0;
		return 0;
	}

	lz = (int)gte_leadingzerocount((uint)sq) & ~1;
	shift = (31 - lz) >> 1;

	if (lz >= 24)
		i = (int)((uint)sq << (lz - 24));
	else
		i = sq >> (24 - lz);

	i -= 64;
	// a negative sum (three squares past 2^31) reads outside the table on
	// the console; nothing in the game makes one
	f = (i >= 0 && i < 192) ? inv_sqrt_tbl[i] : 0;

	out[0] = (f * ix) >> (shift & 31);
	out[1] = (f * iy) >> (shift & 31);
	out[2] = (f * iz) >> (shift & 31);

	return sq;
}

int VectorNormal(VECTOR* v0, VECTOR* v1)
{
	int r[3];
	int sq = VectorNormal_xyz(v0->vx, v0->vy, v0->vz, r);

	v1->vx = r[0];
	v1->vy = r[1];
	v1->vz = r[2];

	return sq;
}

int VectorNormalS(VECTOR* v0, SVECTOR* v1)
{
	int r[3];
	int sq = VectorNormal_xyz(v0->vx, v0->vy, v0->vz, r);

	v1->vx = r[0];
	v1->vy = r[1];
	v1->vz = r[2];

	return sq;
}

int VectorNormalSS(SVECTOR* v0, SVECTOR* v1)
{
	int r[3];
	int sq = VectorNormal_xyz(v0->vx, v0->vy, v0->vz, r);

	v1->vx = r[0];
	v1->vy = r[1];
	v1->vz = r[2];

	return sq;
}

// libgte's arctangent steps, in 4096ths of a turn.
static const int catan_angle_tbl[12] = {
	0x1ff, 0x12e, 0x9f, 0x51, 0x29, 0x14, 0xa, 5, 3, 1, 0, 0
};

int catan(int a)
{
	// Psy-Q's: a is a tangent in 20.12 fixed point, the angle in 4096ths of
	// a turn, by twelve CORDIC steps. Not ratan2(a, ONE), which most tangents
	// give a unit or two apart from (catan(0) is 1). The sums wrap as the
	// console's do.
	int x = ONE;
	int y = a;
	int z = 0;
	int i, nx;

	for (i = 0; i < 12; i++)
	{
		if (y < 0)
		{
			nx = (int)((uint)x - (uint)(y >> i));
			y = (int)((uint)y + (uint)(x >> i));
			z -= catan_angle_tbl[i];
		}
		else
		{
			nx = (int)((uint)x + (uint)(y >> i));
			y = (int)((uint)y - (uint)(x >> i));
			z += catan_angle_tbl[i];
		}
		x = nx;
	}

	return z;
}

int SquareRoot0(int a)
{
	// correct Psy-Q implementation
	int idx;
	int lzcs;
	lzcs = gte_leadingzerocount(a);

	if (lzcs == 32)
		return 0;

	lzcs &= 0xfffffffe;

	if ((lzcs - 24) < 0)
		idx = a >> (24 - lzcs);
	else
		idx = a << (lzcs - 24);

	return SQRT[idx - 64] << (31 - lzcs >> 1) >> 12;
}
