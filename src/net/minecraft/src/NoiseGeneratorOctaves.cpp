#include "NoiseGeneratorOctaves.h"
#if defined(PSP_PLATFORM)
#include "psp/system/PspMeOffload.h"
#endif

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>

#include "MathHelper.h"
#include "NoiseGeneratorPerlin.h"
#include "java/Random.h"

#if PLATFORM_OPENCL_TERRAIN_NOISE
#include "pc/render/PcOpenClAccelerator.h"
#endif

NoiseGeneratorOctaves::NoiseGeneratorOctaves(Random &random, int_t octaveCount, int_t skipFineOctaves)
    : octaves(octaveCount)
    , firstOctave(std::max<int_t>(0, std::min(skipFineOctaves, octaveCount)))
{
    if (octaveCount < 0)
        throw std::invalid_argument("NoiseGeneratorOctaves: negative octave count");
    generatorCollection.reserve(static_cast<std::size_t>(octaves));
    for (int_t i = 0; i < octaves; ++i)
        generatorCollection.emplace_back(new NoiseGeneratorPerlin(random));

    // The skipped generators have already consumed their share of random; the
    // sampling loops below never reach them, so drop their permutation tables.
    for (int_t i = 0; i < firstOctave; ++i)
        generatorCollection[static_cast<std::size_t>(i)].reset();

#if PLATFORM_OPENCL_TERRAIN_NOISE
    // Precompute the OpenCL permutation tables once; nothing mutates them
    // after construction. Skipped (reset) octaves contribute zero tables,
    // exactly as the previous lazy build produced.
    openClPermutations.assign(static_cast<std::size_t>(octaves) * 512, 0);
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (int_t octave = 0; octave < octaves; ++octave)
    {
        std::int32_t *destination = openClPermutations.data() + static_cast<std::size_t>(octave) * 512;
        NoiseGeneratorPerlin *generator = generatorCollection[static_cast<std::size_t>(octave)].get();
        if (generator != nullptr)
        {
            const std::array<int_t, 512> &source = generator->getPermutations();
            for (std::size_t index = 0; index < 512; ++index)
            {
                destination[index] = static_cast<std::int32_t>(source[index]);
                hash ^= static_cast<std::uint64_t>(static_cast<std::uint32_t>(destination[index]));
                hash *= 0x100000001b3ULL;
            }
        }
        else
        {
            for (std::size_t index = 0; index < 512; ++index)
                hash *= 0x100000001b3ULL;
        }
    }
    openClPermutationHash = hash;
#endif
}

static inline double skippedOctaveAmplitude(int_t firstOctave)
{
    double amplitude = 1.0;
    for (int_t i = 0; i < firstOctave; ++i)
        amplitude /= 2.0;
    return amplitude;
}

NoiseGeneratorOctaves::~NoiseGeneratorOctaves() = default;

TerrainNoiseBuffer &NoiseGeneratorOctaves::generateNoiseOctaves(
    TerrainNoiseBuffer &noise, double x, double y, double z,
    int_t sizeX, int_t sizeY, int_t sizeZ,
    double scaleX, double scaleY, double scaleZ)
{
#if PLATFORM_FLOAT_TERRAIN_NOISE
    return generateNoiseOctavesFloat(noise,
                                     static_cast<terrain_coord_real_t>(x),
                                     static_cast<terrain_coord_real_t>(y),
                                     static_cast<terrain_coord_real_t>(z),
                                     sizeX, sizeY, sizeZ,
                                     static_cast<terrain_coord_real_t>(scaleX),
                                     static_cast<terrain_coord_real_t>(scaleY),
                                     static_cast<terrain_coord_real_t>(scaleZ));
#else
    const std::size_t requiredSize = checkedNoiseVolumeSize(sizeX, sizeY, sizeZ);
    noise.resize(requiredSize);
    std::fill(noise.begin(), noise.end(), static_cast<terrain_noise_real_t>(0));
    double amplitude = skippedOctaveAmplitude(firstOctave);
    for (int_t i = firstOctave; i < octaves; ++i)
    {
        double octaveX = x * amplitude * scaleX;
        const double octaveY = y * amplitude * scaleY;
        double octaveZ = z * amplitude * scaleZ;
        long_t wrappedX = MathHelper::floor_double_long(octaveX);
        long_t wrappedZ = MathHelper::floor_double_long(octaveZ);
        octaveX -= static_cast<double>(wrappedX);
        octaveZ -= static_cast<double>(wrappedZ);
        wrappedX %= 16777216LL;
        wrappedZ %= 16777216LL;
        octaveX += static_cast<double>(wrappedX);
        octaveZ += static_cast<double>(wrappedZ);
        generatorCollection[i]->getCanSpawnHere(
            noise,
            static_cast<perlin_real_t>(octaveX),
            static_cast<perlin_real_t>(octaveY),
            static_cast<perlin_real_t>(octaveZ),
            sizeX, sizeY, sizeZ,
            static_cast<perlin_real_t>(scaleX * amplitude),
            static_cast<perlin_real_t>(scaleY * amplitude),
            static_cast<perlin_real_t>(scaleZ * amplitude),
            static_cast<perlin_real_t>(amplitude));
        amplitude /= 2.0;
    }
#endif
    return noise;
}


#if PLATFORM_OPENCL_TERRAIN_NOISE
bool NoiseGeneratorOctaves::submitOpenClNoise(TerrainNoiseBuffer &noise,
                                              double x, double y, double z,
                                              int_t sizeX, int_t sizeY, int_t sizeZ,
                                              double scaleX, double scaleY, double scaleZ)
{
    if (!PcOpenClAccelerator::isNoiseAccelerationEnabled())
        return false;
    if (firstOctave >= octaves)
        return false;

    const std::size_t requiredSize = checkedNoiseVolumeSize(sizeX, sizeY, sizeZ);
    noise.resize(requiredSize);

    // Per-call octave descriptors live in caller-local storage so concurrent
    // workers sharing this generator never alias each other's request data.
    double amplitude = skippedOctaveAmplitude(firstOctave);
    const int_t activeOctaves = octaves - firstOctave;
    std::vector<PcOpenClNoiseOctave> openClOctaves(static_cast<std::size_t>(activeOctaves));
    for (int_t octave = firstOctave; octave < octaves; ++octave)
    {
        // Same reduction as generateNoiseOctaves(): reduce the integer part
        // first, then fold the 24-bit wrapped integer back into the fraction.
        double octaveX = x * amplitude * scaleX;
        const double octaveY = y * amplitude * scaleY;
        double octaveZ = z * amplitude * scaleZ;
        long_t wrappedX = MathHelper::floor_double_long(octaveX);
        long_t wrappedZ = MathHelper::floor_double_long(octaveZ);
        octaveX -= static_cast<double>(wrappedX);
        octaveZ -= static_cast<double>(wrappedZ);
        wrappedX %= 16777216LL;
        wrappedZ %= 16777216LL;
        octaveX += static_cast<double>(wrappedX);
        octaveZ += static_cast<double>(wrappedZ);

        const NoiseGeneratorPerlin &generator = *generatorCollection[static_cast<std::size_t>(octave)];
        PcOpenClNoiseOctave &descriptor = openClOctaves[static_cast<std::size_t>(octave - firstOctave)];
        descriptor.baseX = octaveX;
        descriptor.baseY = octaveY;
        descriptor.baseZ = octaveZ;
        descriptor.offsetX = static_cast<double>(generator.xCoord);
        descriptor.offsetY = static_cast<double>(generator.yCoord);
        descriptor.offsetZ = static_cast<double>(generator.zCoord);
        descriptor.stepX = scaleX * amplitude;
        descriptor.stepY = scaleY * amplitude;
        descriptor.stepZ = scaleZ * amplitude;
        descriptor.inverseAmplitude = 1.0 / amplitude;
        amplitude /= 2.0;
    }

    PcOpenClNoiseRequest request;
    request.sizeX = sizeX;
    request.sizeY = sizeY;
    request.sizeZ = sizeZ;
    request.firstOctave = firstOctave;
    request.octaveCount = activeOctaves;
    request.permutations = openClPermutations.data();
    request.permutationOctaves = octaves;
    request.permutationHash = openClPermutationHash;
    request.octaves = openClOctaves.data();
    request.output = noise.data();
    return PcOpenClAccelerator::submitNoise(request);
}
#endif


#if PLATFORM_FLOAT_TERRAIN_NOISE
TerrainNoiseBuffer &NoiseGeneratorOctaves::generateNoiseOctavesFloat(
    TerrainNoiseBuffer &noise, terrain_coord_real_t x, terrain_coord_real_t y, terrain_coord_real_t z,
    int_t sizeX, int_t sizeY, int_t sizeZ,
    terrain_coord_real_t scaleX, terrain_coord_real_t scaleY, terrain_coord_real_t scaleZ)
{
    const std::size_t requiredSize = checkedNoiseVolumeSize(sizeX, sizeY, sizeZ);
    noise.resize(requiredSize);

#if defined(PSP_PLATFORM)
    // Offload heavy multi-octave 3D/2D terrain noise (e.g. 5x17x5 x 8..16 octaves)
    // to the PSP Media Engine; falls back transparently to SC on PPSSPP or when busy.
    const int_t activeOctaves = octaves - firstOctave;
    if (pspMeIsAvailable() &&
        activeOctaves > 0 && activeOctaves <= PSP_ME_PERLIN3D_MAX_OCTAVES &&
        requiredSize > 0u && requiredSize <= static_cast<std::size_t>(PSP_ME_PERLIN3D_MAX_OUT) &&
        requiredSize * static_cast<std::size_t>(activeOctaves) >= 512u)
    {
        PspMePerlin3DOctave meOcts[PSP_ME_PERLIN3D_MAX_OCTAVES];
        uint8_t mePerms[PSP_ME_PERLIN3D_MAX_OCTAVES][512];
        const uint8_t *mePermPtrs[PSP_ME_PERLIN3D_MAX_OCTAVES];
        perlin_real_t amp = static_cast<perlin_real_t>(skippedOctaveAmplitude(firstOctave));
        for (int_t i = firstOctave; i < octaves; ++i)
        {
            const int_t slot = i - firstOctave;
            perlin_real_t octaveX = static_cast<perlin_real_t>(x) * amp * static_cast<perlin_real_t>(scaleX);
            const perlin_real_t octaveY = static_cast<perlin_real_t>(y) * amp * static_cast<perlin_real_t>(scaleY);
            perlin_real_t octaveZ = static_cast<perlin_real_t>(z) * amp * static_cast<perlin_real_t>(scaleZ);

            long_t wrappedX = MathHelper::floor_double_long(static_cast<double>(octaveX));
            long_t wrappedZ = MathHelper::floor_double_long(static_cast<double>(octaveZ));
            octaveX -= static_cast<perlin_real_t>(wrappedX);
            octaveZ -= static_cast<perlin_real_t>(wrappedZ);
            wrappedX %= 16777216LL;
            wrappedZ %= 16777216LL;
            octaveX += static_cast<perlin_real_t>(wrappedX);
            octaveZ += static_cast<perlin_real_t>(wrappedZ);

            const NoiseGeneratorPerlin &gen = *generatorCollection[static_cast<std::size_t>(i)];
            meOcts[slot].baseX = static_cast<float>(octaveX + gen.xCoord);
            meOcts[slot].baseY = static_cast<float>(octaveY + gen.yCoord);
            meOcts[slot].baseZ = static_cast<float>(octaveZ + gen.zCoord);
            meOcts[slot].scaleX = static_cast<float>(static_cast<perlin_real_t>(scaleX) * amp);
            meOcts[slot].scaleY = static_cast<float>(static_cast<perlin_real_t>(scaleY) * amp);
            meOcts[slot].scaleZ = static_cast<float>(static_cast<perlin_real_t>(scaleZ) * amp);
            meOcts[slot].invAmp = 1.0f / static_cast<float>(amp);
            meOcts[slot].pad = 0.0f;

            const auto &srcPerm = gen.getPermutations();
            for (int_t p = 0; p < 512; ++p)
                mePerms[slot][p] = static_cast<uint8_t>(srcPerm[static_cast<std::size_t>(p)] & 0xff);
            mePermPtrs[slot] = mePerms[slot];
            amp *= 0.5f;
        }
        if (pspMePerlin3D(sizeX, sizeY, sizeZ, activeOctaves, meOcts, mePermPtrs, noise.data()))
            return noise;
    }
#endif

    std::fill(noise.begin(), noise.end(), static_cast<terrain_noise_real_t>(0));

    perlin_real_t amplitude = static_cast<perlin_real_t>(skippedOctaveAmplitude(firstOctave));
    for (int_t i = firstOctave; i < octaves; ++i)
    {
        perlin_real_t octaveX = static_cast<perlin_real_t>(x) * amplitude * static_cast<perlin_real_t>(scaleX);
        const perlin_real_t octaveY = static_cast<perlin_real_t>(y) * amplitude * static_cast<perlin_real_t>(scaleY);
        perlin_real_t octaveZ = static_cast<perlin_real_t>(z) * amplitude * static_cast<perlin_real_t>(scaleZ);

        long_t wrappedX = MathHelper::floor_double_long(static_cast<double>(octaveX));
        long_t wrappedZ = MathHelper::floor_double_long(static_cast<double>(octaveZ));
        octaveX -= static_cast<perlin_real_t>(wrappedX);
        octaveZ -= static_cast<perlin_real_t>(wrappedZ);
        wrappedX %= 16777216LL;
        wrappedZ %= 16777216LL;
        octaveX += static_cast<perlin_real_t>(wrappedX);
        octaveZ += static_cast<perlin_real_t>(wrappedZ);

        generatorCollection[i]->getCanSpawnHere(
            noise, octaveX, octaveY, octaveZ,
            sizeX, sizeY, sizeZ,
            static_cast<perlin_real_t>(scaleX) * amplitude,
            static_cast<perlin_real_t>(scaleY) * amplitude,
            static_cast<perlin_real_t>(scaleZ) * amplitude,
            amplitude);
        amplitude *= 0.5f;
    }
    return noise;
}
#endif

TerrainNoiseBuffer &NoiseGeneratorOctaves::getBiomeGenForCoords(
    TerrainNoiseBuffer &noise, int_t x, int_t z, int_t sizeX, int_t sizeZ,
    double scaleX, double scaleZ, double amplitudeScale)
{
    (void)amplitudeScale;
#if PLATFORM_FLOAT_TERRAIN_NOISE
    return getBiomeGenForCoordsFloat(noise, x, z, sizeX, sizeZ,
                                     static_cast<terrain_coord_real_t>(scaleX),
                                     static_cast<terrain_coord_real_t>(scaleZ),
                                     static_cast<terrain_coord_real_t>(amplitudeScale));
#else
    return generateNoiseOctaves(noise, static_cast<double>(x), 10.0, static_cast<double>(z),
                                sizeX, 1, sizeZ, scaleX, 1.0, scaleZ);
#endif
}

#if PLATFORM_FLOAT_TERRAIN_NOISE
TerrainNoiseBuffer &NoiseGeneratorOctaves::getBiomeGenForCoordsFloat(
    TerrainNoiseBuffer &noise, int_t x, int_t z, int_t sizeX, int_t sizeZ,
    terrain_coord_real_t scaleX, terrain_coord_real_t scaleZ, terrain_coord_real_t amplitudeScale)
{
    (void)amplitudeScale;
    return generateNoiseOctavesFloat(noise,
                                     static_cast<terrain_coord_real_t>(x),
                                     static_cast<terrain_coord_real_t>(10.0f),
                                     static_cast<terrain_coord_real_t>(z),
                                     sizeX, 1, sizeZ,
                                     scaleX, static_cast<terrain_coord_real_t>(1.0f), scaleZ);
}
#endif
