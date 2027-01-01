/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Foobar; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
#include "qbsp.h"

// Per-emitted-brush detail flags (indexed by dbrush outputNumber). BSP brushes
// only store a shaderNum, so per-brush detail flags from the .map are not
// otherwise recoverable after the compile; the sidecar .srf stores this bitset
// for the standalone -optimizecollision pass.
static unsigned char *emittedBrushDetailBits;
static int emittedBrushDetailBytes;

qboolean EmittedBrushDetail(int brushNum)
{
	if ( !emittedBrushDetailBits || brushNum < 0 ||
	     brushNum >= emittedBrushDetailBytes * 8 )
		return qfalse;
	return ( emittedBrushDetailBits[brushNum >> 3] & ( 1 << ( brushNum & 7 ) ) ) != 0;
}

static void RecordEmittedBrushDetail( int brushNum, qboolean detail )
{
	int needed = ( brushNum >> 3 ) + 1;

	if ( needed > emittedBrushDetailBytes )
	{
		int newBytes = emittedBrushDetailBytes ? emittedBrushDetailBytes * 2 : 1024;
		unsigned char *newBits;

		while ( newBytes < needed )
			newBytes *= 2;
		newBits = realloc( emittedBrushDetailBits, newBytes );
		if ( !newBits )
			Error( "out of memory" );
		memset( newBits + emittedBrushDetailBytes, 0, newBytes - emittedBrushDetailBytes );
		emittedBrushDetailBits = newBits;
		emittedBrushDetailBytes = newBytes;
	}

	if ( detail )
		emittedBrushDetailBits[brushNum >> 3] |= (unsigned char)( 1 << ( brushNum & 7 ) );
	else
		emittedBrushDetailBits[brushNum >> 3] &= (unsigned char)~( 1 << ( brushNum & 7 ) );
}

/*
============
EmitShader
============
*/
int	EmitShader( const char *shader ) {
	int				i;
	shaderInfo_t	*si;

	if ( !shader ) {
		shader = "noshader";
	}

	for ( i = 0 ; i < numShaders ; i++ ) {
		if ( !Q_stricmp( shader, dshaders[i].shader ) ) {
			return i;
		}
	}

	if ( i == MAX_MAP_SHADERS ) {
		Error( "MAX_MAP_SHADERS" );
	}
	numShaders++;
	strcpy( dshaders[i].shader, shader );

	si = ShaderInfoForShader( shader );
	dshaders[i].surfaceFlags = si->surfaceFlags;
	dshaders[i].contentFlags = si->contents;

	return i;
}


/*
============
EmitPlanes

There is no oportunity to discard planes, because all of the original
brushes will be saved in the map.
============
*/
void EmitPlanes (void)
{
	int			i;
	dplane_t	*dp;
	plane_t		*mp;

	mp = mapplanes;
	for (i=0 ; i<nummapplanes ; i++, mp++)
	{
		dp = &dplanes[numplanes];
		VectorCopy ( mp->normal, dp->normal);
		dp->dist = mp->dist;
		numplanes++;
	}
}



/*
==================
EmitLeaf
==================
*/
void EmitLeaf (node_t *node)
{
	dleaf_t				*leaf_p;
	bspbrush_t			*b;
	drawSurfRef_t		*dsr;

	// emit a leaf
	if (numleafs >= game->maxMapLeafs)
		Error ("game->maxMapLeafs");

	leaf_p = &dleafs[numleafs];
	numleafs++;

	leaf_p->cluster = node->cluster;
	leaf_p->area = node->area;

	//
	// write bounding box info
	//	
	VectorCopy (node->mins, leaf_p->mins);
	VectorCopy (node->maxs, leaf_p->maxs);
	
	//
	// write the leafbrushes
	//
	leaf_p->firstLeafBrush = numleafbrushes;
	for ( b = node->brushlist ; b ; b = b->next ) {
		if ( numleafbrushes >= game->maxMapLeafBrushes ) {
			Error( "game->maxMapLeafBrushes limit reached" );
		}
		dleafbrushes[numleafbrushes] = b->original->outputNumber;
		numleafbrushes++;
	}
	leaf_p->numLeafBrushes = numleafbrushes - leaf_p->firstLeafBrush;

	//
	// write the surfaces visible in this leaf
	//
	if ( node->opaque ) {
		return;		// no leaffaces in solids
	}
	
	// add the drawSurfRef_t drawsurfs
	leaf_p->firstLeafSurface = numleafsurfaces;
	for ( dsr = node->drawSurfReferences ; dsr ; dsr = dsr->nextRef ) {
		if ( numleafsurfaces >= game->maxMapLeafSurfaces)
			Error ("game->maxMapLeafSurfaces limit reached");
		dleafsurfaces[numleafsurfaces] = dsr->outputNumber;
		numleafsurfaces++;			
	}


	leaf_p->numLeafSurfaces = numleafsurfaces - leaf_p->firstLeafSurface;
}


/*
============
EmitDrawNode_r
============
*/
int EmitDrawNode_r (node_t *node)
{
	dnode_t	*n;
	int		i;

	if (node->planenum == PLANENUM_LEAF)
	{
		EmitLeaf (node);
		return -numleafs;
	}

	// emit a node	
	if (numnodes >= game->maxMapNodes)
		Error ("game->maxMapNodes");
	n = &dnodes[numnodes];
	numnodes++;

	VectorCopy (node->mins, n->mins);
	VectorCopy (node->maxs, n->maxs);

	if (node->planenum & 1)
		Error ("WriteDrawNodes_r: odd planenum");
	n->planeNum = node->planenum;

	//
	// recursively output the other nodes
	//	
	for (i=0 ; i<2 ; i++)
	{
		if (node->children[i]->planenum == PLANENUM_LEAF)
		{
			n->children[i] = -(numleafs + 1);
			EmitLeaf (node->children[i]);
		}
		else
		{
			n->children[i] = numnodes;	
			EmitDrawNode_r (node->children[i]);
		}
	}

	return n - dnodes;
}

//=========================================================



/*
============
SetModelNumbers
============
*/
void SetModelNumbers (void)
{
	int		i;
	int		models;
	char	value[32];

	models = 1;
	for ( i=1 ; i<num_entities ; i++ ) {
		if ( entities[i].brushes || entities[i].patches || entities[i].trisoups ) {
			snprintf ( value, sizeof(value), "*%i", models );
			models++;
			SetKeyValue (&entities[i], "model", value);
		}
	}

}

/*
============
SetLightStyles
============
*/
#define	MAX_SWITCHED_LIGHTS	32
void SetLightStyles (void)
{
	int		stylenum;
	const char	*t;
	entity_t	*e;
	int		i, j;
	char	value[32];
	char	lighttargets[MAX_SWITCHED_LIGHTS][64];


	// any light that is controlled (has a targetname)
	// must have a unique style number generated for it

	stylenum = 0;
	for (i=1 ; i<num_entities ; i++)
	{
		e = &entities[i];

		t = ValueForKey (e, "classname");
		if (Q_strncasecmp (t, "light", 5))
			continue;
		t = ValueForKey (e, "targetname");
		if (!t[0])
			continue;
		
		// find this targetname
		for (j=0 ; j<stylenum ; j++)
			if (!strcmp (lighttargets[j], t))
				break;
		if (j == stylenum)
		{
			if (stylenum == MAX_SWITCHED_LIGHTS)
				Error ("stylenum == MAX_SWITCHED_LIGHTS");
			strcpy (lighttargets[j], t);
			stylenum++;
		}
		snprintf (value, sizeof(value), "%i", 32 + j);
		SetKeyValue (e, "style", value);
	}

}

//===========================================================

/*
==================
BeginBSPFile
==================
*/
void BeginBSPFile( void ) {
	// these values may actually be initialized
	// if the file existed when loaded, so clear them explicitly
	nummodels = 0;
	numplanes = 0;
	numnodes = 0;
	numbrushes = 0;
	numbrushsides = 0;
	numleafsurfaces = 0;
	numleafbrushes = 0;
	numDrawSurfaces = 0;
	numDrawVerts = 0;
	numDrawIndexes = 0;
	numFogs = 0;

	// leave leaf 0 as an error, because leafs are referenced as
	// negative number nodes
	numleafs = 1;
}


/*
============
FixBrushSides
============
*/
void FixBrushSides(void) {
	int i, j;
	entity_t *e;
	bspbrush_t *b;
	side_t *s;

	_printf("--- FixBrushSides ---\n");

	for (i = 0; i < num_entities; i++) {
		e = &entities[i];
		for (b = e->brushes; b; b = b->next) {
			for (j = 0; j < b->numsides; j++) {
				s = &b->sides[j];
				if (s->backSide) {
					continue;
				}
				if (s->outputNum >= 0 && s->outputNum < numbrushsides) {
					dbrushsides[s->outputNum].surfaceNum = s->surfaceNum;
				}
			}
		}
	}
	_printf("done.\n");
}

/*
============
NudgeLightEntities

Pushes light entities off BSP leaf boundary planes to avoid 
floating-point indeterminism during raytracing.
============
*/
#define LIGHT_PLANE_DETECT 0.250f
#define LIGHT_PLANE_PUSH 0.5f

void NudgeLightEntities(void) {
	int i;
	entity_t *e;
	const char *classname;
	const char *origin_str;
	vec3_t origin;
	float d;
	int nudged_count = 0;

	int b_num;
	bspbrush_t *b;
	side_t *s, *touch_side;
	float max_d;

	_printf("--- NudgeLightEntities ---\n");

	for (i = 1; i < num_entities; i++) {
		e = &entities[i];
		classname = ValueForKey(e, "classname");
		
		if (Q_strncasecmp(classname, "light", 5)) {
			continue;
		}

		origin_str = ValueForKey(e, "origin");
		if (!origin_str[0]) {
			continue;
		}

		GetVectorForKey(e, "origin", origin);

		// Check against ALL brushes in ALL entities (including detail brushes in worldspawn)
		for (b_num = 0; b_num < num_entities; b_num++) {
			for (b = entities[b_num].brushes; b; b = b->next) {
				max_d = -999999.0f;
				touch_side = NULL;

				// Find the plane the point is closest to being "outside" of
				for (int j = 0; j < b->numsides; j++) {
					s = &b->sides[j];
					plane_t *p = &mapplanes[s->planenum];
					d = DotProduct(origin, p->normal) - p->dist;
					
					if (d > max_d) {
						max_d = d;
						touch_side = s;
					}
				}

				// If max_d > LIGHT_PLANE_DETECT, the point is strictly outside the brush.
				// If max_d < -LIGHT_PLANE_DETECT, the point is deep inside the brush.
				// If it's between those, it's touching the face of touch_side!
				if (max_d > -LIGHT_PLANE_DETECT && max_d < LIGHT_PLANE_DETECT && touch_side) {
					plane_t *p = &mapplanes[touch_side->planenum];
					
					if (max_d >= 0) {
						VectorMA(origin, LIGHT_PLANE_PUSH - max_d, p->normal, origin);
					} else {
						VectorMA(origin, LIGHT_PLANE_PUSH - max_d, p->normal, origin); 
					}
					nudged_count++;
				}
			}
		}

		// Write the nudged origin back to the entity as a float string
		{
			char buf[64];
			snprintf(buf, sizeof(buf), "%f %f %f", origin[0], origin[1], origin[2]);
			SetKeyValue(e, "origin", buf);
		}
	}

	_printf("%d light entities nudged off planes.\n", nudged_count);
}

/*
============
EndBSPFile
============
*/
void EndBSPFile( void ) {
	char	path[1024];

	FixBrushSides ();
	EmitPlanes ();

	NudgeLightEntities();

	UnparseEntities ();

	// write the map
	path[0] = '\0';
	if (!Q_AppendString(path, sizeof(path), source) ||
	    !Q_AppendString(path, sizeof(path), ".bsp"))
		Error("BSP output path is too long");
	_printf ("Writing %s\n", path);
	WriteBSPFile (path);
}


//===========================================================

/*
============
EmitBrushes
============
*/
void EmitBrushes ( bspbrush_t *brushes ) {
	int				j;
	dbrush_t		*db;
	bspbrush_t		*b;
	dbrushside_t	*cp;

    for ( b = brushes ; b ; b = b->next ) {
        if ( b->nosolid ) {
            continue; // render-only: no collision brush in the BSP at all
        }
        if ( numbrushes >= MAX_MAP_BRUSHES_LIMIT ) {
			Error( "MAX_MAP_BRUSHES_LIMIT" );
		}
		b->outputNumber = numbrushes;
		RecordEmittedBrushDetail( b->outputNumber, b->detail );
		db = &dbrushes[numbrushes];
		numbrushes++;

		db->shaderNum = EmitShader( b->contentShader->shader );
		db->firstSide = numbrushsides;

		// don't emit any generated backSide sides
		db->numSides = 0;
		for ( j=0 ; j<b->numsides ; j++ ) {
			if ( b->sides[j].backSide ) {
				continue;
			}
			if ( numbrushsides == game->maxMapBrushSides ) {
				Error( "game->maxMapBrushSides limit reached");
			}
			cp = &dbrushsides[numbrushsides];
			b->sides[j].outputNum = numbrushsides;
			b->sides[j].surfaceNum = -1;
			db->numSides++;
			numbrushsides++;
			cp->planeNum = b->sides[j].planenum;
			cp->shaderNum = EmitShader( b->sides[j].shaderInfo->shader );
			cp->surfaceNum = -1;
		}
	}

}


/*
==================
BeginModel
==================
*/
void BeginModel( void ) {
	dmodel_t	*mod;
	bspbrush_t	*b;
	entity_t	*e;
	vec3_t		mins, maxs;
	parseMesh_t	*p;
	int			i;

	if ( nummodels == MAX_MAP_MODELS ) {
		Error( "MAX_MAP_MODELS" );
	}
	mod = &dmodels[nummodels];

	//
	// bound the brushes
	//
	e = &entities[entity_num];

	ClearBounds (mins, maxs);
	for ( b = e->brushes ; b ; b = b->next ) {
		if ( !b->numsides ) {
			continue;	// not a real brush (origin brush, etc)
		}
		AddPointToBounds (b->mins, mins, maxs);
		AddPointToBounds (b->maxs, mins, maxs);
	}

	for ( p = e->patches ; p ; p = p->next ) {
		for ( i = 0 ; i < p->mesh.width * p->mesh.height ; i++ ) {
			AddPointToBounds( p->mesh.verts[i].xyz, mins, maxs );
		}
	}

	VectorCopy (mins, mod->mins);
	VectorCopy (maxs, mod->maxs);

	mod->firstSurface = numDrawSurfaces;
	mod->firstBrush = numbrushes;

	EmitBrushes( e->brushes );
}




/*
==================
EndModel
==================
*/
void EndModel( node_t *headnode ) {
	dmodel_t	*mod;

	qprintf ("--- EndModel ---\n");

	mod = &dmodels[nummodels];
	EmitDrawNode_r (headnode);
	mod->numSurfaces = numDrawSurfaces - mod->firstSurface;
	mod->numBrushes = numbrushes - mod->firstBrush;

	nummodels++;
}

