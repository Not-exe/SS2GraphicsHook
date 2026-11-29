#pragma once

// Built-in draw signatures from the verified SS2DLSS configuration.
// This table describes mesh families, not permanent engine actor IDs. The
// shadow system assigns a distinct R8 mask ID for each frame-local instance.
#include <Windows.h>
#include <d3d11.h>
#include <climits>
#include <cstdint>
#include <algorithm>
#include <string>

namespace ActorMeshProfiles
{
static constexpr UINT kMaxProfiles = 128;
static constexpr UINT kMaxRanges = 8;
struct Range
{
    UINT count = 0, start = 0, occurrences = 0;
    UINT drawsPerActor = 0; // 0 inherits Profile::instancesPerActor.
};
struct Profile
{
    UINT number = 0;
    UINT vertexBytes = 0, stride = 0, indexBytes = 0;
    UINT indexBits = 16, rangeCount = 0;
    UINT instancesPerActor = 1;
    INT baseVertex = 0;
    // A catalogued world prop (furniture, crates, consoles). Never matched
    // as a character: with [ActorShadows] PropCasters=1 only catalogued
    // props cast, through the prop shadow maps (grouped by light and kept
    // while off screen), so partial fixtures such as wall pipes cast nothing.
    bool prop = false;
    // Also gets the short screen-space item shadow on top of its shadow map
    // (the annelid eggs: their squat shape benefits from the contact shadow).
    bool screenShadows = false;
    // Motion vectors only, no shadow (a moving platform): captured every
    // frame for the motion pass, never drawn into a shadow map.
    bool motionOnly = false;
    Range ranges[kMaxRanges]{};
};
static Profile profiles[kMaxProfiles]{};
static UINT profileCount = 0;
static uint64_t currentFrame = UINT64_MAX;
static bool loaded = false;
// The profile matched by the previous draw this frame. Where two profiles
// share a range on identical buffers, the part belongs to the character
// whose other parts were just drawn.
static UINT lastProfile = 0;

struct Candidate { UINT profile, range; };
static Candidate candidates[kMaxProfiles * kMaxRanges]{};
static UINT candidateCount = 0;

static void Load(const std::wstring& /* legacy INI path */)
{
    if (loaded) return;
    {
        Profile p{};
        p.number = 1;
        p.vertexBytes = 81620;
        p.stride = 44;
        p.indexBytes = 11964;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {5940, 0, 0, 0};
        p.ranges[1] = {42, 5940, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 2;
        p.vertexBytes = 51172;
        p.stride = 44;
        p.indexBytes = 10896;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 3;
        p.ranges[0] = {4212, 0, 0, 0};
        p.ranges[1] = {1236, 4212, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 3;
        p.vertexBytes = 111496;
        p.stride = 44;
        p.indexBytes = 13524;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {6642, 0, 0, 0};
        p.ranges[1] = {120, 6642, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 5;
        p.vertexBytes = 109824;
        p.stride = 44;
        p.indexBytes = 17832;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 3;
        p.instancesPerActor = 1;
        p.ranges[0] = {5820, 0, 0, 5};
        p.ranges[1] = {2118, 5820, 0, 1};
        p.ranges[2] = {978, 7938, 0, 1};
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 6;
        p.vertexBytes = 54720;
        p.stride = 40;
        p.indexBytes = 2736;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {1140, 228, 0, 0};
        p.screenShadows = true;
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 7;
        p.vertexBytes = 54648;
        p.stride = 44;
        p.indexBytes = 11268;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {5634, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 8;
        p.vertexBytes = 73700;
        p.stride = 44;
        p.indexBytes = 14484;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {7242, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        Profile p{};
        p.number = 9;
        p.vertexBytes = 45408;
        p.stride = 44;
        p.indexBytes = 9804;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {4902, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Female crew member (body, a small part, head/hair). Identified
        // with the object isolation probe: each material range is drawn
        // three times in a row for the one character, with the same
        // per-draw constants, so three draws make one actor.
        Profile p{};
        p.number = 10;
        p.vertexBytes = 52404;
        p.stride = 44;
        p.indexBytes = 11328;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 3;
        p.instancesPerActor = 3;
        p.ranges[0] = {4026, 0, 0, 0};
        p.ranges[1] = {144, 4026, 0, 0};
        p.ranges[2] = {1494, 4170, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Male crew member whose buffers are the same size as the profile 18
        // human/corpse mesh (50644 / 10944 bytes) but whose parts are packed in a
        // different order (body first).
        // Like the female crew, each part is drawn three times per character.
        Profile p{};
        p.number = 11;
        p.vertexBytes = 50644;
        p.stride = 44;
        p.indexBytes = 10944;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 3;
        p.instancesPerActor = 3;
        p.ranges[0] = {4068, 0, 0, 0};
        p.ranges[1] = {144, 4068, 0, 0};
        p.ranges[2] = {1260, 4212, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Mutilated crew corpse (headless body; the head and limbs are
        // separate objects). A posed character mesh drawn three times in a
        // row, like the other crew, so it gets a real shadow map instead of
        // the screen-space object shadow, which cannot follow its pose.
        Profile p{};
        p.number = 13;
        p.vertexBytes = 41492;
        p.stride = 44;
        p.indexBytes = 8712;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 3;
        p.ranges[0] = {4356, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Crew corpse on the same mesh as profile 11 (identical buffers),
        // with the upper body drawn as one part (4068 + 144 = 4212) instead
        // of two. Its legs (1260 @ 4212) are the same range as profile 11's:
        // Match keeps them with whichever of the two was drawn just before.
        Profile p{};
        p.number = 14;
        p.vertexBytes = 50644;
        p.stride = 44;
        p.indexBytes = 10944;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 3;
        p.ranges[0] = {4212, 0, 0, 0};
        p.ranges[1] = {1260, 4212, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Woman corpse on the same mesh as profile 10, upper body drawn as one
        // part (4026 + 144 = 4170). Legs (1494 @ 4170) shared with profile 10.
        Profile p{};
        p.number = 15;
        p.vertexBytes = 52404;
        p.stride = 44;
        p.indexBytes = 11328;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 3;
        p.ranges[0] = {4170, 0, 0, 0};
        p.ranges[1] = {1494, 4170, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Military mutant, found with the creature capture. Like profile 5,
        // the body is drawn five times in a row for the one creature and the
        // second part once.
        Profile p{};
        p.number = 16;
        p.vertexBytes = 122276;
        p.stride = 44;
        p.indexBytes = 21672;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {9837, 0, 0, 5};
        p.ranges[1] = {999, 9837, 0, 1};
        profiles[profileCount++] = p;
    }
    {
        // Woman on the same buffers as profile 10 (52404 / 11328 bytes) but
        // with her parts packed in a different order (small part, legs,
        // then body), found with the creature capture. Each part is drawn
        // three times for the one character, like the other crew.
        Profile p{};
        p.number = 17;
        p.vertexBytes = 52404;
        p.stride = 44;
        p.indexBytes = 11328;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 3;
        p.instancesPerActor = 3;
        p.ranges[0] = {144, 0, 0, 0};
        p.ranges[1] = {1494, 144, 0, 0};
        p.ranges[2] = {4026, 1638, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Human corpse (and the hybrids on the same mesh) with the parts in
        // the original order: small part, legs, body. This used to be a
        // separate hard-coded path in ContextHook.cpp that gave every draw
        // its own shadow caster; each part is drawn three times for the one
        // character, like the other crew, so it is grouped by three here.
        Profile p{};
        p.number = 18;
        p.vertexBytes = 50644;
        p.stride = 44;
        p.indexBytes = 10944;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 3;
        p.instancesPerActor = 3;
        p.ranges[0] = {144, 0, 0, 0};
        p.ranges[1] = {1260, 144, 0, 0};
        p.ranges[2] = {4068, 1404, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Spider, found with the creature capture. One part, drawn five times
        // in a row for the one creature (the game's rendering passes, which
        // is why the capture showed several layers turning magenta). Shares
        // the 4068@0 range with profile 11 but not its buffer sizes.
        Profile p{};
        p.number = 19;
        p.vertexBytes = 38896;
        p.stride = 44;
        p.indexBytes = 8136;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {4068, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Assault robot, found with the creature capture: body and a small
        // part, each drawn five times in a row for the one robot.
        Profile p{};
        p.number = 20;
        p.vertexBytes = 111892;
        p.stride = 44;
        p.indexBytes = 14616;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 5;
        p.ranges[0] = {7080, 0, 0, 0};
        p.ranges[1] = {228, 7080, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Damaged protocol droid (captured with prop capture, 001 of the
        // second batch). Its range was drawn five times in a row with one
        // droid in view, as with the other five-pass meshes here.
        Profile p{};
        p.number = 39;
        p.vertexBytes = 73744;
        p.stride = 44;
        p.indexBytes = 11112;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {5556, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Working turret (enemy; prop capture 003/004). Its one range was
        // drawn twice in a row with one turret in view.
        Profile p{};
        p.number = 49;
        p.vertexBytes = 55040;
        p.stride = 40;
        p.indexBytes = 3816;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 2;
        p.ranges[0] = {1824, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Tram (prop capture 004, fourth batch), captured at
        // -17.70 -17.50 -26.25. Catalogued as a character rather than a
        // prop: props are captured only now and then and give no motion
        // vectors, so a moving tram smeared under the upscaler. As a
        // character it is captured every frame and its motion is written
        // over the camera motion, like the enemies'.
        Profile p{};
        p.number = 53;
        p.vertexBytes = 7520;
        p.stride = 40;
        p.indexBytes = 528;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {264, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Enemy (prop captures 005-010, fourth batch). Its range was drawn
        // five times in a row in every capture, as with the protocol droid
        // and the assault robot.
        Profile p{};
        p.number = 54;
        p.vertexBytes = 64460;
        p.stride = 44;
        p.indexBytes = 12204;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {6078, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Robot (prop captures 001-006, fifth batch), captured around
        // 57.25 -88.33 -25.96. Its range was drawn five times in a row in
        // every capture, as with the other robots.
        Profile p{};
        p.number = 55;
        p.vertexBytes = 107096;
        p.stride = 44;
        p.indexBytes = 13164;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 5;
        p.ranges[0] = {6462, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Corpse (prop captures 001-003 and 005-007, sixth batch: two
        // corpses, at 79.99 -75.70 -26.15 and -38.91 -5.25 -9.67, share this
        // mesh). Body and a second part, each drawn three times in a row per
        // corpse, like the corpse in profile 2.
        Profile p{};
        p.number = 58;
        p.vertexBytes = 50424;
        p.stride = 44;
        p.indexBytes = 10896;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 3;
        p.ranges[0] = {4170, 0, 0, 0};
        p.ranges[1] = {1278, 4170, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Security camera (prop capture 003, seventh batch), captured at
        // 65.59 22.57 40.71. A character rather than a prop because it
        // turns: captured every frame, its shadow follows the rotation and
        // its motion vectors keep it from smearing.
        Profile p{};
        p.number = 60;
        p.vertexBytes = 31840;
        p.stride = 40;
        p.indexBytes = 2208;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1014, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Elevator platform (prop capture 003, eighth batch), captured at
        // 0.00 -0.00 22.35. Motion vectors only, so the moving platform does
        // not smear under the upscaler; it casts no shadow.
        Profile p{};
        p.number = 63;
        p.motionOnly = true;
        p.vertexBytes = 14560;
        p.stride = 40;
        p.indexBytes = 1056;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {528, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Flying enemy (prop capture 006, eighth batch), captured at
        // 115.44 5.28 33.57. Body and a small part, each drawn five times in
        // a row, like the other five-pass meshes.
        Profile p{};
        p.number = 65;
        p.vertexBytes = 43120;
        p.stride = 44;
        p.indexBytes = 9468;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 5;
        p.ranges[0] = {4590, 0, 0, 0};
        p.ranges[1] = {144, 4590, 0, 0};
        profiles[profileCount++] = p;
    }
    // ---- Props (PropCasters=1: only these cast) ---------------------
    // Paste profiles captured with Prop catalogue capture (F11) here, with
    // p.prop = true. Numbers continue from the creatures and objects.
    {
        // SS2PropCapture_001, captured at -149.05 -72.50 -6.22
        Profile p{};
        p.number = 21;
        p.prop = true;
        p.vertexBytes = 16960;
        p.stride = 40;
        p.indexBytes = 1200;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {582, 18, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_002-004, captured at -124.24 -70.98 -6.82
        Profile p{};
        p.number = 22;
        p.prop = true;
        p.vertexBytes = 16160;
        p.stride = 40;
        p.indexBytes = 1176;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {330, 0, 0, 0};
        p.ranges[1] = {228, 348, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_005, captured at -147.50 -61.50 -6.31
        Profile p{};
        p.number = 23;
        p.prop = true;
        p.vertexBytes = 21040;
        p.stride = 40;
        p.indexBytes = 1560;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {732, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_006, captured at -158.79 -129.69 -6.00
        Profile p{};
        p.number = 24;
        p.prop = true;
        p.vertexBytes = 41280;
        p.stride = 40;
        p.indexBytes = 2808;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1362, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_007, captured at -201.84 -104.47 -9.50
        Profile p{};
        p.number = 25;
        p.prop = true;
        p.vertexBytes = 136640;
        p.stride = 40;
        p.indexBytes = 10224;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {5112, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_008-010, captured at -150.00 -112.00 6.00 (and two more beside it)
        Profile p{};
        p.number = 26;
        p.prop = true;
        p.vertexBytes = 77440;
        p.stride = 40;
        p.indexBytes = 5640;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {2820, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_011, captured at -164.00 -14.00 -2.19
        Profile p{};
        p.number = 27;
        p.prop = true;
        p.vertexBytes = 23840;
        p.stride = 40;
        p.indexBytes = 1608;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {804, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_012, captured at -84.12 -134.00 -2.00
        Profile p{};
        p.number = 28;
        p.prop = true;
        p.vertexBytes = 40320;
        p.stride = 40;
        p.indexBytes = 3120;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1560, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_013, captured at -84.12 -134.00 -12.00
        Profile p{};
        p.number = 29;
        p.prop = true;
        p.vertexBytes = 109440;
        p.stride = 40;
        p.indexBytes = 8304;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {4152, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_014, captured at -96.75 -105.00 -2.50
        Profile p{};
        p.number = 30;
        p.prop = true;
        p.vertexBytes = 20480;
        p.stride = 40;
        p.indexBytes = 1560;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {780, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_015, captured at -101.75 -104.50 1.00
        Profile p{};
        p.number = 31;
        p.prop = true;
        p.vertexBytes = 14400;
        p.stride = 40;
        p.indexBytes = 1032;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {516, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_016, captured at -83.33 -97.11 -2.00
        Profile p{};
        p.number = 32;
        p.prop = true;
        p.vertexBytes = 97920;
        p.stride = 40;
        p.indexBytes = 7128;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {3564, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_017, captured at -194.01 68.67 7.33
        Profile p{};
        p.number = 33;
        p.prop = true;
        p.vertexBytes = 32320;
        p.stride = 40;
        p.indexBytes = 2280;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1140, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_018, captured at -191.00 86.50 7.88
        Profile p{};
        p.number = 34;
        p.prop = true;
        p.vertexBytes = 15120;
        p.stride = 40;
        p.indexBytes = 1116;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {534, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_019, captured at -197.00 97.50 -7.00
        Profile p{};
        p.number = 35;
        p.prop = true;
        p.vertexBytes = 45680;
        p.stride = 40;
        p.indexBytes = 3144;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1572, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_020, captured at -125.45 56.93 11.35
        Profile p{};
        p.number = 36;
        p.prop = true;
        p.vertexBytes = 8240;
        p.stride = 40;
        p.indexBytes = 516;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {231, 0, 0, 0};
        profiles[profileCount++] = p;
    }

    {
        // SS2PropCapture_021, captured at -84.50 88.25 -3.88
        Profile p{};
        p.number = 37;
        p.prop = true;
        p.vertexBytes = 46480;
        p.stride = 40;
        p.indexBytes = 3192;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1596, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_022, captured at -15.00 134.75 -2.86
        Profile p{};
        p.number = 38;
        p.prop = true;
        p.vertexBytes = 68560;
        p.stride = 40;
        p.indexBytes = 4836;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {2382, 36, 0, 0};
        profiles[profileCount++] = p;
    }

    {
        // SS2PropCapture_002 (second batch), captured at -171.21 362.12 -21.47
        Profile p{};
        p.number = 40;
        p.prop = true;
        p.vertexBytes = 45440;
        p.stride = 40;
        p.indexBytes = 3240;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1596, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_003 (second batch), captured at -85.96 415.73 -21.95
        Profile p{};
        p.number = 41;
        p.prop = true;
        p.vertexBytes = 34960;
        p.stride = 40;
        p.indexBytes = 2412;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1206, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_004 (second batch), captured at 69.00 -136.25 -4.25
        Profile p{};
        p.number = 42;
        p.prop = true;
        p.vertexBytes = 18560;
        p.stride = 40;
        p.indexBytes = 1392;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {648, 48, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_005 (second batch), captured at -86.95 98.50 -10.70
        Profile p{};
        p.number = 43;
        p.prop = true;
        p.vertexBytes = 27840;
        p.stride = 40;
        p.indexBytes = 1908;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {954, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_006 (second batch), captured at -92.58 100.68 -14.68
        Profile p{};
        p.number = 44;
        p.prop = true;
        p.vertexBytes = 19680;
        p.stride = 40;
        p.indexBytes = 1440;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {720, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_007+008 small plant and pot (second batch), captured at -86.50 43.80 0.10
        Profile p{};
        p.number = 45;
        p.prop = true;
        p.vertexBytes = 49280;
        p.stride = 40;
        p.indexBytes = 3432;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {522, 0, 0, 0};
        p.ranges[1] = {1194, 522, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // SS2PropCapture_009+010 large plant and pot (second batch), captured at -101.46 37.38 -0.50
        Profile p{};
        p.number = 46;
        p.prop = true;
        p.vertexBytes = 281040;
        p.stride = 40;
        p.indexBytes = 20916;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {522, 0, 0, 0};
        p.ranges[1] = {9936, 522, 0, 0};
        profiles[profileCount++] = p;
    }

    {
        // Destroyed turret, larger piece (prop capture 001, third batch),
        // captured at -106.40 -125.29 -25.13
        Profile p{};
        p.number = 47;
        p.prop = true;
        p.vertexBytes = 38560;
        p.stride = 40;
        p.indexBytes = 2652;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1326, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Destroyed turret, smaller piece (prop capture 002, third batch),
        // captured at -109.46 -123.43 -26.30
        Profile p{};
        p.number = 48;
        p.prop = true;
        p.vertexBytes = 14000;
        p.stride = 40;
        p.indexBytes = 936;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {468, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Prop capture 001 (fourth batch), captured at 189.58 6.81 -39.50
        Profile p{};
        p.number = 50;
        p.prop = true;
        p.vertexBytes = 106720;
        p.stride = 40;
        p.indexBytes = 8004;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {3822, 180, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Prop capture 002 (fourth batch), captured at 158.12 14.24 -38.00
        Profile p{};
        p.number = 51;
        p.prop = true;
        p.vertexBytes = 64720;
        p.stride = 40;
        p.indexBytes = 4320;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {960, 0, 0, 0};
        p.ranges[1] = {1200, 960, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Prop capture 003 (fourth batch), captured at 98.99 38.66 -38.82
        Profile p{};
        p.number = 52;
        p.prop = true;
        p.vertexBytes = 9440;
        p.stride = 40;
        p.indexBytes = 696;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {330, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Prop capture 008 (fifth batch), captured at 76.41 -5.87 -26.44
        Profile p{};
        p.number = 56;
        p.prop = true;
        p.vertexBytes = 9600;
        p.stride = 40;
        p.indexBytes = 744;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {372, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Prop capture 009 (fifth batch), captured at -6.67 18.89 -23.50
        Profile p{};
        p.number = 57;
        p.prop = true;
        p.vertexBytes = 123600;
        p.stride = 40;
        p.indexBytes = 8532;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {3744, 0, 0, 0};
        p.ranges[1] = {522, 3744, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Prop capture 004 (sixth batch), captured at -12.13 -87.31 -49.99
        Profile p{};
        p.number = 59;
        p.prop = true;
        p.vertexBytes = 67760;
        p.stride = 40;
        p.indexBytes = 3396;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1434, 264, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Table (prop capture 001, eighth batch), captured at 36.82 0.14 46.00
        Profile p{};
        p.number = 61;
        p.prop = true;
        p.vertexBytes = 16560;
        p.stride = 40;
        p.indexBytes = 1248;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {576, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Chair (prop capture 002, eighth batch), captured at 89.25 -38.04 46.00
        Profile p{};
        p.number = 62;
        p.prop = true;
        p.vertexBytes = 32320;
        p.stride = 40;
        p.indexBytes = 2280;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 1;
        p.instancesPerActor = 1;
        p.ranges[0] = {1086, 0, 0, 0};
        profiles[profileCount++] = p;
    }
    {
        // Potted hanging plant (prop captures 004+005, eighth batch): pot
        // and plant, captured at -244.18 -400.93 -4.70
        Profile p{};
        p.number = 64;
        p.prop = true;
        p.vertexBytes = 69200;
        p.stride = 40;
        p.indexBytes = 5124;
        p.indexBits = 16;
        p.baseVertex = 0;
        p.rangeCount = 2;
        p.instancesPerActor = 1;
        p.ranges[0] = {330, 0, 0, 0};
        p.ranges[1] = {2232, 330, 0, 0};
        profiles[profileCount++] = p;
    }

    for (UINT i = 0; i < profileCount; ++i)
        for (UINT r = 0; r < profiles[i].rangeCount; ++r)
            candidates[candidateCount++] = {i, r};
    std::sort(candidates, candidates + candidateCount,
        [](const Candidate& a, const Candidate& b) {
            const auto& x = profiles[a.profile].ranges[a.range];
            const auto& y = profiles[b.profile].ranges[b.range];
            if (x.count != y.count) return x.count < y.count;
            if (x.start != y.start) return x.start < y.start;
            if (profiles[a.profile].baseVertex != profiles[b.profile].baseVertex)
                return profiles[a.profile].baseVertex < profiles[b.profile].baseVertex;
            if (a.profile != b.profile) return a.profile < b.profile;
            return a.range < b.range;
        });
    loaded = true;
}
static UINT Count() { return profileCount; }

// Binary lookup rejects unrelated draws without D3D calls. For signatures
// sharing a draw range, query the current bindings/descriptors just once.
// No persistent buffer-pointer cache: replacement buffers cannot hit stale data.
// Whether the matched profile keeps the screen-space item shadow as well.
// Whether the matched profile only wants motion vectors (no shadow).
static bool MotionOnly(UINT number)
{
    for (UINT i = 0; i < profileCount; ++i)
        if (profiles[i].number == number) return profiles[i].motionOnly;
    return false;
}
static bool WantsScreenShadows(UINT number)
{
    for (UINT i = 0; i < profileCount; ++i)
        if (profiles[i].number == number) return profiles[i].screenShadows;
    return false;
}
// The profile number of a known mesh range (0 = none), and whether it is a
// catalogued prop, for the capture report.
static UINT KnownNumber(UINT count, UINT start, INT baseVertex, UINT vertexBytes,
    UINT stride, UINT indexBytes, DXGI_FORMAT format, bool* prop = nullptr)
{
    for (UINT i = 0; i < profileCount; ++i)
    {
        const Profile& p = profiles[i];
        if (p.vertexBytes != vertexBytes || p.stride != stride ||
            p.indexBytes != indexBytes || p.baseVertex != baseVertex ||
            format != (p.indexBits == 16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT))
            continue;
        for (UINT r = 0; r < p.rangeCount; ++r)
            if (p.ranges[r].count == count && p.ranges[r].start == start)
            {
                if (prop) *prop = p.prop;
                return p.number;
            }
    }
    return 0;
}
static UINT PropCount()
{
    UINT count = 0;
    for (UINT i = 0; i < profileCount; ++i) count += profiles[i].prop ? 1u : 0u;
    return count;
}
// Whether the bound draw is part of a catalogued prop.
static bool IsCatalogedProp(ID3D11DeviceContext* context, UINT count,
    UINT start, INT baseVertex)
{
    if (!context) return false;
    bool any = false;
    for (UINT i = 0; i < profileCount && !any; ++i)
    {
        if (!profiles[i].prop || profiles[i].baseVertex != baseVertex) continue;
        for (UINT r = 0; r < profiles[i].rangeCount; ++r)
            if (profiles[i].ranges[r].count == count &&
                profiles[i].ranges[r].start == start) { any = true; break; }
    }
    if (!any) return false;
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    UINT stride = 0, vbOffset = 0, ibOffset = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
    context->IAGetIndexBuffer(&ib, &format, &ibOffset);
    D3D11_BUFFER_DESC vd{}, id{};
    const bool valid = vb && ib && vbOffset == 0 && ibOffset == 0;
    if (valid) { vb->GetDesc(&vd); ib->GetDesc(&id); }
    if (vb) vb->Release();
    if (ib) ib->Release();
    if (!valid) return false;
    for (UINT i = 0; i < profileCount; ++i)
    {
        const Profile& p = profiles[i];
        if (!p.prop || p.baseVertex != baseVertex ||
            p.vertexBytes != vd.ByteWidth || p.stride != stride ||
            p.indexBytes != id.ByteWidth || format !=
                (p.indexBits == 16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT))
            continue;
        for (UINT r = 0; r < p.rangeCount; ++r)
            if (p.ranges[r].count == count && p.ranges[r].start == start)
                return true;
    }
    return false;
}
static bool Match(ID3D11DeviceContext* context, uint64_t frame,
    UINT count, UINT start, INT baseVertex,
    uint64_t& outKey, UINT& outProfile)
{
    if (!context || !candidateCount) return false;
    const auto compare = [&](const Candidate& c) {
        const Profile& p = profiles[c.profile];
        const Range& r = p.ranges[c.range];
        if (r.count != count) return r.count < count ? -1 : 1;
        if (r.start != start) return r.start < start ? -1 : 1;
        if (p.baseVertex != baseVertex) return p.baseVertex < baseVertex ? -1 : 1;
        return 0;
    };
    UINT lo = 0, hi = candidateCount;
    while (lo < hi)
    {
        const UINT mid = lo + (hi - lo) / 2;
        if (compare(candidates[mid]) < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo == candidateCount || compare(candidates[lo]) != 0) return false;
    if (currentFrame != frame)
    {
        currentFrame = frame;
        for (UINT i = 0; i < profileCount; ++i)
            for (auto& r : profiles[i].ranges) r.occurrences = 0;
        lastProfile = 0;
    }
    ID3D11Buffer* vb = nullptr;
    ID3D11Buffer* ib = nullptr;
    UINT stride = 0, vbOffset = 0, ibOffset = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    context->IAGetVertexBuffers(0, 1, &vb, &stride, &vbOffset);
    context->IAGetIndexBuffer(&ib, &format, &ibOffset);
    D3D11_BUFFER_DESC vd{}, id{};
    const bool valid = vb && ib && vbOffset == 0 && ibOffset == 0;
    if (valid) { vb->GetDesc(&vd); ib->GetDesc(&id); }
    if (vb) vb->Release();
    if (ib) ib->Release();
    if (!valid) return false;
    // All profiles this draw fits; prefer the one drawn just before.
    UINT chosen = UINT_MAX;
    for (UINT n = lo; n < candidateCount && compare(candidates[n]) == 0; ++n)
    {
        const Profile& p = profiles[candidates[n].profile];
        if (p.prop) continue;
        if (vd.ByteWidth != p.vertexBytes || stride != p.stride ||
            id.ByteWidth != p.indexBytes || format !=
                (p.indexBits == 16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT)) continue;
        if (chosen == UINT_MAX || p.number == lastProfile) chosen = n;
        if (p.number == lastProfile) break;
    }
    for (UINT n = chosen; n != UINT_MAX; n = UINT_MAX)
    {
        Profile& p = profiles[candidates[n].profile];
        Range& r = p.ranges[candidates[n].range];
        // Keep the previous per-range cap and grouping/identity semantics.
        if (r.occurrences >= 255) return false;
        const UINT instance = r.occurrences++;
        const UINT divisor = r.drawsPerActor ? r.drawsPerActor : p.instancesPerActor;
        outProfile = p.number;
        lastProfile = p.number;
        outKey = ((0x50524600ull | p.number) << 32) | (instance / divisor + 1u);
        return true;
    }
    return false;
}
} // namespace ActorMeshProfiles
