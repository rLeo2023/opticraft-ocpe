#include "ClippingHelper.h"
#include "platform/PlatformConfig.h"
#include <cstdint>

#if PLATFORM_PSP
static inline int32_t pspVfpuPlaneDotSign(const float plane[4], float x, float y, float z)
{
    int32_t bits;
    __asm__ volatile(
        "ulv.q  C000.q, 0(%1)\n"
        "mtv    %2, S010\n"
        "mtv    %3, S011\n"
        "mtv    %4, S012\n"
        "vone.s S013\n"
        "vdot.q S020, C000.q, C010.q\n"
        "mfv    %0, S020\n"
        : "=r"(bits)
        : "r"(plane), "r"(x), "r"(y), "r"(z)
    );
    return bits;
}
#endif

ClippingHelper::ClippingHelper()
{
	for (int i = 0; i < 16; i++)
	{
		projectionMatrix[i] = 0.0f;
		modelviewMatrix[i] = 0.0f;
		clippingMatrix[i] = 0.0f;
		for (int j = 0; j < 16; j++)
			frustum[i][j] = 0.0f;
	}
}

// A box lies entirely behind a plane exactly when the corner that maximises the
// plane equation is still behind it, so one selected corner replaces the eight
// equivalent Java tests. Preserve Java's double arithmetic by default; the
// low-CPU profile keeps the original PS2 single-precision shortcut.
bool ClippingHelper::isBoxInFrustum(double d, double d1, double d2, double d3, double d4, double d5)
{
#if PLATFORM_PSP
	return isBoxInFrustumF((float)d, (float)d1, (float)d2, (float)d3, (float)d4, (float)d5);
#endif
#if PLATFORM_CONSOLE_LOW
	using frustum_real_t = float;
#else
	using frustum_real_t = double;
#endif
	const frustum_real_t minX = (frustum_real_t)d, minY = (frustum_real_t)d1, minZ = (frustum_real_t)d2;
	const frustum_real_t maxX = (frustum_real_t)d3, maxY = (frustum_real_t)d4, maxZ = (frustum_real_t)d5;

	for (int i = 0; i < 6; i++)
	{
		const frustum_real_t a = (frustum_real_t)frustum[i][0];
		const frustum_real_t b = (frustum_real_t)frustum[i][1];
		const frustum_real_t c = (frustum_real_t)frustum[i][2];

		const frustum_real_t px = a > 0 ? maxX : minX;
		const frustum_real_t py = b > 0 ? maxY : minY;
		const frustum_real_t pz = c > 0 ? maxZ : minZ;

		if (a * px + b * py + c * pz + (frustum_real_t)frustum[i][3] <= 0)
			return false;
	}
	return true;
}

// Same maximising-corner argument, plus its mirror: the box is entirely in FRONT
// of a plane exactly when the corner that MINIMISES the plane equation is still
// in front of it. Checking both corners per plane classifies the box in one pass.
//
// The planes ClippingHelperImpl builds are not normalised, which is fine here --
// only the sign of the plane equation is read, never a distance.
int ClippingHelper::classifyBox(double d, double d1, double d2, double d3, double d4, double d5)
{
#if PLATFORM_PSP
	return classifyBoxF((float)d, (float)d1, (float)d2, (float)d3, (float)d4, (float)d5);
#endif
#if PLATFORM_CONSOLE_LOW
	using frustum_real_t = float;
#else
	using frustum_real_t = double;
#endif
	const frustum_real_t minX = (frustum_real_t)d, minY = (frustum_real_t)d1, minZ = (frustum_real_t)d2;
	const frustum_real_t maxX = (frustum_real_t)d3, maxY = (frustum_real_t)d4, maxZ = (frustum_real_t)d5;

	bool fully = true;

	for (int i = 0; i < 6; i++)
	{
		const frustum_real_t a = (frustum_real_t)frustum[i][0];
		const frustum_real_t b = (frustum_real_t)frustum[i][1];
		const frustum_real_t c = (frustum_real_t)frustum[i][2];
		const frustum_real_t w = (frustum_real_t)frustum[i][3];

		const frustum_real_t px = a > 0 ? maxX : minX;
		const frustum_real_t py = b > 0 ? maxY : minY;
		const frustum_real_t pz = c > 0 ? maxZ : minZ;

		if (a * px + b * py + c * pz + w <= 0)
			return 0;

		// Once one plane cuts the box the answer can only be "intersecting", so
		// stop paying for the second corner.
		if (fully)
		{
			const frustum_real_t nx = a > 0 ? minX : maxX;
			const frustum_real_t ny = b > 0 ? minY : maxY;
			const frustum_real_t nz = c > 0 ? minZ : maxZ;

			if (a * nx + b * ny + c * nz + w <= 0)
				fully = false;
		}
	}

	return fully ? 2 : 1;
}

bool ClippingHelper::isBoxInFrustumF(float minX, float minY, float minZ, float maxX, float maxY, float maxZ)
{
	for (int i = 0; i < 6; i++)
	{
		const float a = frustum[i][0];
		const float b = frustum[i][1];
		const float c = frustum[i][2];
		const float px = a > 0.0f ? maxX : minX;
		const float py = b > 0.0f ? maxY : minY;
		const float pz = c > 0.0f ? maxZ : minZ;
#if PLATFORM_PSP
		if (pspVfpuPlaneDotSign(frustum[i], px, py, pz) <= 0)
			return false;
#else
		if (a * px + b * py + c * pz + frustum[i][3] <= 0.0f)
			return false;
#endif
	}
	return true;
}

int ClippingHelper::classifyBoxF(float minX, float minY, float minZ, float maxX, float maxY, float maxZ)
{
	bool fully = true;
	for (int i = 0; i < 6; i++)
	{
		const float a = frustum[i][0];
		const float b = frustum[i][1];
		const float c = frustum[i][2];
		const float px = a > 0.0f ? maxX : minX;
		const float py = b > 0.0f ? maxY : minY;
		const float pz = c > 0.0f ? maxZ : minZ;
#if PLATFORM_PSP
		if (pspVfpuPlaneDotSign(frustum[i], px, py, pz) <= 0)
			return 0;
		if (fully)
		{
			const float nx = a > 0.0f ? minX : maxX;
			const float ny = b > 0.0f ? minY : maxY;
			const float nz = c > 0.0f ? minZ : maxZ;
			if (pspVfpuPlaneDotSign(frustum[i], nx, ny, nz) <= 0)
				fully = false;
		}
#else
		const float w = frustum[i][3];
		if (a * px + b * py + c * pz + w <= 0.0f)
			return 0;
		if (fully)
		{
			const float nx = a > 0.0f ? minX : maxX;
			const float ny = b > 0.0f ? minY : maxY;
			const float nz = c > 0.0f ? minZ : maxZ;
			if (a * nx + b * ny + c * nz + w <= 0.0f)
				fully = false;
		}
#endif
	}
	return fully ? 2 : 1;
}
