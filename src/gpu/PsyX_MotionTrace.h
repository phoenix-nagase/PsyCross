#ifndef PSYX_MOTIONTRACE_H
#define PSYX_MOTIONTRACE_H

// The motion trace's records of what is drawn (PsyX_MotionTrace.cpp): each polygon, line and sprite of
// a scene, where its corners were drawn and what projected them. Each does nothing while no trace is
// recorded.

#include "PsyX_GPU.h"
#include "PsyX/PsyX_render.h"

// Whether a trace is being recorded this scene
extern int g_traceOn;

// The id the GTE's next projection gets (PsyX_Trace_Object): the game's group and object, and the
// vertex's number among the object's; 0 for none
unsigned long long Trace_NextVertex(void);

// The group and object the game named last (PsyX_Trace_Object), as a vertex's id without its number
// (to be ORed with one of 16 bits); 0 for none
unsigned long long Trace_CurrentObject(void);

// A primitive's parsing begins and ends (ParsePrimitive); between, the corners it was drawn with,
// before they are moved to the emulator's frame (x, y in the drawing area's pixels, w the depth for
// perspective or 0, id the vertex's from the GTE's table or 0)
void Trace_Begin(P_TAG* tag);
void Trace_Corners(const GrVertex* vertex, const unsigned long long* id, int count);
void Trace_End(P_TAG* tag);
// The same for a polygon that is not a console's packet (a mesh's): its code and its texture's word
void Trace_EndPolygon(int code, unsigned int texture);
// The polygon being made is drawn by its depths (PsyX_Depth_Add): its line's perspective 2
void Trace_Depth(void);

// A primitive's line as numbers (PsyX_Between_*: a scene drawn again with its primitives moved writes
// their lines again from them)
struct TracePrim
{
	int list, code, persp, corners, texcoords;
	unsigned int texture, page, clut;
	float x[4], y[4], w[4];
	unsigned long long id[4];
	unsigned char u[4], v[4];
};

// The last primitive's line, once: 1 and its numbers if a line was written since the last call
int Trace_TakeLast(TracePrim* prim);
// A primitive's line written in the scene being traced
void Trace_WritePrim(const TracePrim& prim);
// The scene being traced begun again, without its lines, with the game's note label: a scene drawn
// again in the place of what the game drew
void Trace_RestartScene(const char* label);
// The scene being traced set aside while another is traced (a frame drawn between, while the game's
// next is being drawn), and taken up again
void Trace_SuspendScene(void);
void Trace_ResumeScene(void);

// A textured primitive's places in its texture (MakeTexcoordQuad, MakeTexcoordTriangle, MakeTexcoordRect),
// corner by corner as Trace_Corners has them: u, v, and the first's page and palette
void Trace_Texcoords(const GrVertex* vertex, int count);

// A scene begins and ends (PsyX_BeginScene, PsyX_EndScene)
void Trace_BeginScene(void);
void Trace_EndScene(void);

#endif
