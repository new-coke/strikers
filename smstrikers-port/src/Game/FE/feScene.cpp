#include "Game/FE/feScene.h"

#include "NL/nlDebug.h"
#include "NL/nlFileGC.h"
#include "NL/nlMemory.h"
#include "port/endian.h"
#include "dolphin/os.h"
extern "C" void* port_fen_convert(const void*, unsigned long,
                                  const void*, unsigned long);
#include "NL/gl/glMatrix.h"
#include "NL/nlDLRing.h"
#include "NL/nlString.h"
#include "Game/FE/feAnimation.h"
#include "Game/FE/fePresentation.h"
#include "Game/FE/tlComponent.h"
#include "Game/FE/tlInstance.h"
#include "Game/FE/tlSlide.h"

bool gSebringLoadPackageToVirtualMemory = false;

struct FE_FILE_HEADER
{
    char Thumbprint[4];
    unsigned int Version;
    unsigned int DataLength;
    unsigned int PointerTableLength;
};

class QueueResourceLoadCallback
{
public:
    void Callback(FEResourceHandle*);
    FEResourceManager* m_resourceManager;
};

class UnloadResourceCallback
{
public:
    void Callback(FEResourceHandle*);
    FEResourceManager* m_resourceManager;
};

// PORT: Menu highlight components ("high" and "highlite") retract full-width bars just past the
// 4:3 frame edges, which leaves them visible in widescreen margins. Shift their retracted keyframes
// and resting positions outward by delta, visiting each shared pointer at most once.
namespace
{
struct PortHighlightShiftCtx
{
    float delta;
    float designWidth;
    const void* seen[512];
    int seenCount;

    bool mark(const void* p)
    {
        if (p == NULL)
            return false;
        for (int i = 0; i < seenCount; i++)
            if (seen[i] == p)
                return false;
        if (seenCount < (int)(sizeof seen / sizeof seen[0]))
            seen[seenCount++] = p;
        return true;
    }
};

static bool PortIsHighlightComponentName(const char* name)
{
    if (name == NULL || name[0] == '\0')
        return false;
    const unsigned long h = nlStringLowerHash(name);
    static const unsigned long kHigh = nlStringLowerHash("high");
    static const unsigned long kHighlite = nlStringLowerHash("highlite");
    return h == kHigh || h == kHighlite;
}

static float PortRestingX(const TLSlide* slide, const TLInstance* inst)
{
    if (slide != NULL && slide->m_animations != NULL)
    {
        FEAnimation* anim = nlDLRingGetStart<FEAnimation>(slide->m_animations);
        while (anim != NULL)
        {
            if (anim->m_pTLInstanceTarget == inst && anim->m_cast_type == 1
                && anim->m_type == eAnimPosition && anim->m_DLRingHead != NULL)
            {
                v3AnimationKeyframe* end = (v3AnimationKeyframe*)anim->m_DLRingHead;
                return end->pKeyFrameDataX.m_fPoint;
            }
            if (nlDLRingIsEnd<FEAnimation>(slide->m_animations, anim))
                break;
            anim = anim->m_next;
        }
    }
    return inst->GetPosition().f.x;
}

static void PortShiftHighlightSlide(TLSlide* slide, float parentX, PortHighlightShiftCtx& ctx)
{
    if (slide == NULL || !ctx.mark(slide))
        return;

    // Retracted/entry highlight bars have their inner edge within ~70 units of +/-halfDesign
    // (Main Menu: -390/-260; DoubleHighlite: +/-315/+/-290), whereas open bars cross well inside
    // the frame (Main Menu: +300; DoubleHighlite: +/-0.6).
    const float halfDesign = 0.5f * ctx.designWidth;
    const float edgeBand = halfDesign - 70.0f;

    if (slide->m_animations != NULL)
    {
        FEAnimation* anim = nlDLRingGetStart<FEAnimation>(slide->m_animations);
        while (anim != NULL)
        {
            TLInstance* target = anim->m_pTLInstanceTarget;
            if (anim->m_cast_type == 1 && anim->m_type == eAnimPosition && target != NULL
                && target->GetType() == TLAT_IMAGE && ctx.mark(anim))
            {
                float sx = target->GetScale().f.x;
                if (sx < 0.0f)
                    sx = -sx;
                if (100.0f * sx >= ctx.designWidth * 0.99f && anim->m_DLRingHead != NULL)
                {
                    const float halfW = 50.0f * sx;
                    v3AnimationKeyframe* head = (v3AnimationKeyframe*)anim->m_DLRingHead;
                    v3AnimationKeyframe* key = nlDLRingGetStart<v3AnimationKeyframe>(head);
                    while (key != NULL)
                    {
                        const bool isEndSentinel =
                            (key->pKeyFrameDataX.m_fControl1 == -1.0f
                             && key->pKeyFrameDataX.m_fControl2 == -1.0f);
                        float* values[3] = {
                            &key->pKeyFrameDataX.m_fPoint,
                            &key->pKeyFrameDataX.m_fControl1,
                            &key->pKeyFrameDataX.m_fControl2,
                        };
                        const int count = isEndSentinel ? 1 : 3;
                        for (int i = 0; i < count; i++)
                        {
                            const float worldCenter = parentX + *values[i];
                            if (worldCenter + halfW <= -edgeBand)
                                *values[i] -= ctx.delta;
                            else if (worldCenter - halfW >= edgeBand)
                                *values[i] += ctx.delta;
                        }
                        if (nlDLRingIsEnd<v3AnimationKeyframe>(head, key))
                            break;
                        key = key->m_next;
                    }
                }
            }
            if (nlDLRingIsEnd<FEAnimation>(slide->m_animations, anim))
                break;
            anim = anim->m_next;
        }
    }

    if (slide->m_instances != NULL)
    {
        TLInstance* inst = nlDLRingGetStart<TLInstance>(slide->m_instances);
        while (inst != NULL)
        {
            if (inst->GetType() == TLAT_IMAGE && ctx.mark(inst))
            {
                float sx = inst->GetScale().f.x;
                if (sx < 0.0f)
                    sx = -sx;
                if (100.0f * sx >= ctx.designWidth * 0.99f)
                {
                    const float halfW = 50.0f * sx;
                    feVector3 pos = inst->GetPosition();
                    const float worldCenter = parentX + pos.f.x;
                    if (worldCenter + halfW <= -edgeBand)
                        inst->SetAssetPosition(pos.f.x - ctx.delta, pos.f.y, pos.f.z);
                    else if (worldCenter - halfW >= edgeBand)
                        inst->SetAssetPosition(pos.f.x + ctx.delta, pos.f.y, pos.f.z);
                }
            }
            if (nlDLRingIsEnd<TLInstance>(slide->m_instances, inst))
                break;
            inst = inst->m_next;
        }
    }
}

static void PortWalkSlidesForHighlights(TLSlide* firstSlide, float parentX, PortHighlightShiftCtx& ctx);

static void PortWalkInstancesForHighlights(const TLSlide* owningSlide, TLInstance* head, float parentX, PortHighlightShiftCtx& ctx)
{
    if (head == NULL)
        return;
    TLInstance* inst = nlDLRingGetStart<TLInstance>(head);
    while (inst != NULL)
    {
        const float instX = parentX + PortRestingX(owningSlide, inst);
        if (inst->GetType() == TLAT_COMPONENT && inst->m_component != NULL)
        {
            TLSlide* childSlides = inst->m_component->pChildren;
            if (PortIsHighlightComponentName(inst->m_szName)
                || PortIsHighlightComponentName(inst->m_component->m_szName))
            {
                if (childSlides != NULL)
                {
                    TLSlide* s = childSlides;
                    do
                    {
                        PortShiftHighlightSlide(s, instX, ctx);
                        s = s->m_next;
                    } while (s != NULL && s != childSlides);
                }
            }
            else if (childSlides != NULL && ctx.mark(inst->m_component))
            {
                PortWalkSlidesForHighlights(childSlides, instX, ctx);
            }
        }
        if (inst->pChildren != NULL)
            PortWalkInstancesForHighlights(owningSlide, inst->pChildren, instX, ctx);

        if (nlDLRingIsEnd<TLInstance>(head, inst))
            break;
        inst = inst->m_next;
    }
}

static void PortWalkSlidesForHighlights(TLSlide* firstSlide, float parentX, PortHighlightShiftCtx& ctx)
{
    if (firstSlide == NULL)
        return;
    TLSlide* s = firstSlide;
    do
    {
        if (s->m_instances != NULL)
            PortWalkInstancesForHighlights(s, s->m_instances, parentX, ctx);
        s = s->m_next;
    } while (s != NULL && s != firstSlide);
}

static void PortSyncHighlightShift(FEScene* scene)
{
    if (scene == NULL || scene->m_pFEPackage == NULL)
        return;
    FEPresentation* pres = scene->m_pFEPackage->GetPresentation();
    if (pres == NULL || pres->m_slides == NULL)
        return;

    const float designWidth = glGetOrthographicHeight() * (4.0f / 3.0f);
    float shift = 0.5f * (glGetOrthographicWidth() - designWidth);
    if (shift < 0.0f)
        shift = 0.0f;
    if (shift == scene->mPortHighlightShift)
        return;

    PortHighlightShiftCtx ctx;
    ctx.delta = shift - scene->mPortHighlightShift;
    ctx.designWidth = designWidth;
    ctx.seenCount = 0;
    PortWalkSlidesForHighlights(pres->m_slides, 0.0f, ctx);
    scene->mPortHighlightShift = shift;
}
} // namespace

/**
 * Offset/Address/Size: 0x0 | 0x80209D74 | size: 0x24
 */
void FEScene::Update(float dt)
{
    PortSyncHighlightShift(this);
    m_pFEPackage->Update(dt);
}

/**
 * Offset/Address/Size: 0x24 | 0x80209D98 | size: 0x4
 */
void FEScene::AllResourcesLoadedCallback()
{
    // EMPTY
}

/**
 * Offset/Address/Size: 0x28 | 0x80209D9C | size: 0x24
 */
void QueueResourceLoadCallback::Callback(FEResourceHandle* handle)
{
    m_resourceManager->QueueResourceLoad(handle);
}

/**
 * Offset/Address/Size: 0x4C | 0x80209DC0 | size: 0x70
 */
void FEScene::UnloadPackage()
{
    UnloadResourceCallback unloadResourceCallback;
    unloadResourceCallback.m_resourceManager = FEResourceManager::Instance();
    nlWalkRing<FEResourceHandle, UnloadResourceCallback>(m_pFEPackage->m_pResourceList, &unloadResourceCallback, &UnloadResourceCallback::Callback);
    FEResourceManager::Instance()->UnloadResource(&m_feSceneResourceHandle);
}

/**
 * Offset/Address/Size: 0xBC | 0x80209E30 | size: 0x24
 */
void UnloadResourceCallback::Callback(FEResourceHandle* handle)
{
    m_resourceManager->UnloadResource(handle);
}

static inline void RelocatePointer(unsigned long* pPointer, void* pData)
{
    unsigned long value = *pPointer;
    unsigned long mask = ~((value + 1) | ((unsigned long)-1 - value));
    unsigned long sum = value + (uintptr_t)pData;
    mask = (unsigned long)((long)mask >> 31);
    *pPointer = sum & ~mask;
}

/**
 * Offset/Address/Size: 0xE0 | 0x80209E54 | size: 0x26C
 */
bool FEScene::LoadPackage(const char* szPackageFileName)
{
    nlFile* file;
    FE_FILE_HEADER FenHdr ATTRIBUTE_ALIGN(32);
    void* pData;
    unsigned long* pPointerLocation;
    unsigned long* pLastPointer;
    unsigned long* pCurrentPointer;
    unsigned long* pPointer;

    file = nlOpen(szPackageFileName);
    nlRead(file, &FenHdr, 0x10);
    // PORT: Thumbprint is four chars; the three lengths behind it are big-endian and every read below is sized from them.
    port_be32_array((char*)&FenHdr + 4, 3);

    // PORT: scene loads are rare and are the natural suspects when something goes wrong at a particular moment.
    if (getenv("STRIKERS_LOG_SCENES") != NULL)
        OSReport("[port] LoadPackage(%s)\n", szPackageFileName);

    if (gSebringLoadPackageToVirtualMemory)
    {
        pData = nlVirtualAlloc(FenHdr.DataLength, false);
        if (pData == NULL)
        {
            nlBreak();
        }
        nlReadToVirtualMemory(file, pData, FenHdr.DataLength, 0x4000);
    }
    else
    {
        pData = nlMalloc(FenHdr.DataLength, 0x20, false);
        nlRead(file, pData, FenHdr.DataLength);
    }

    pPointerLocation = (unsigned long*)nlMalloc(FenHdr.PointerTableLength, 0x20, true);
    nlRead(file, pPointerLocation, FenHdr.PointerTableLength);
    nlClose(file);
    // PORT: the table is 32-bit big-endian blob offsets.
    port_be32_array(pPointerLocation, FenHdr.PointerTableLength / 4);

    // PORT: relocation in place is replaced by a conversion.
    {
        void* pConverted = port_fen_convert(pData, FenHdr.DataLength,
                                            pPointerLocation,
                                            FenHdr.PointerTableLength);
        nlFree(pPointerLocation);
        nlFree(pData);
        if (pConverted == NULL)
        {
            OSReport("FEScene::LoadPackage(%s): conversion failed\n",
                     szPackageFileName);
            return false;
        }
        m_pFEPackage = (FEPackage*)pConverted;
    }
    (void)pLastPointer;
    (void)pCurrentPointer;
    (void)pPointer;

    file = (nlFile*)m_pFEPackage;
    QueueResourceLoadCallback cb;

    cb.m_resourceManager = FEResourceManager::Instance();
    m_feSceneResourceHandle.m_pFESceneContext = this;
    m_feSceneResourceHandle.m_hashID = m_uHashID;
    m_feSceneResourceHandle.m_next = 0;
    m_feSceneResourceHandle.m_prev = 0;
    m_feSceneResourceHandle.m_type = FERT_SCENE;

    FEResourceManager::Instance()->QueueResourceLoad(&m_feSceneResourceHandle);
    nlWalkRing<FEResourceHandle, QueueResourceLoadCallback>(((FEPackage*)file)->m_pResourceList, &cb, &QueueResourceLoadCallback::Callback);
    PortSyncHighlightShift(this);
    return true;
}

/**
 * Offset/Address/Size: 0x34C | 0x8020A0C0 | size: 0x7C
 */
FEScene::~FEScene()
{
    if (m_pFEPackage != NULL)
    {
        if (gSebringLoadPackageToVirtualMemory)
        {
            nlVirtualFree(m_pFEPackage);
        }
        else
        {
            delete[] m_pFEPackage;
        }
        m_pFEPackage = NULL;
        m_uHashID = 0;
    }
}

/**
 * Offset/Address/Size: 0x3C8 | 0x8020A13C | size: 0x8C
 */
FEScene::FEScene()
    : m_pFEPackage(NULL)
    , m_uHashID(0)
    , m_bValid(false)
    , m_uRenderView(0)
    , mPortHighlightShift(0.0f)
{
    nlVector3 FROM;
    nlVec3Set(FROM, 0.0f, 0.0f, 600.0f);
    nlVector3 TO;
    nlVec3Set(TO, 0.0f, 0.0f, 0.0f);
    nlVector3 UP;
    nlVec3Set(UP, 0.0f, 1.0f, 0.0f);
    glMatrixLookAt(m_matView, FROM, TO, UP);
}
