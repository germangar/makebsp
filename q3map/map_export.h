#ifndef __MAP_EXPORT_H__
#define __MAP_EXPORT_H__

void ExportMapAsBrushPrimitives(const char *filename);

// Explicit side texture-projection conversions, independent of g_bBrushPrimit.
void ConvertLegacySideToBrushPrimitives(side_t *s);
void ConvertBrushPrimitiveSideToLegacy(side_t *s);

#endif
