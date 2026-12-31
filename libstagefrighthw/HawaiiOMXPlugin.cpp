/*
 * Copyright (C) 2010 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "BrcmOMXPlugin.h"
#include "H264DecoderComponent.h"
#include "H264EncoderComponent.h"

#include <dlfcn.h>
#include <string.h>

#include <map>
#include <string>
#include <mutex>
#include <set>

#include <system/graphics.h>
#include <OMX_Component.h>
#include <OMX_IndexExt.h>

#include <media/hardware/HardwareAPI.h>
#include <media/stagefright/foundation/ADebug.h>


namespace android {

/*
 * Compatibility layer for the Broadcom (hawaii) OMX components.
 *
 * The vendor components differ from what stock stagefright expects. Instead of
 * patching frameworks/av, the differences are fixed up here by hooking the
 * component's function table after it has been created:
 *
 *  - output colour format: the decoders report OMX_COLOR_FormatYCbYCr but
 *    deliver planar YUV 4:2:0 buffers; present them as YUV420Planar, or as
 *    HAL_PIXEL_FORMAT_YV12 when decoding to a native window, and translate
 *    back to YUV420Planar for the component.
 *  - the component returns OMX_ErrorBadParameter instead of OMX_ErrorNoMore
 *    when OMX_IndexParamVideoPortFormat enumeration runs out.
 *  - OMX_IndexConfigPriority / OMX_IndexConfigOperatingRate and
 *    OMX_IndexParamConsumerUsageBits are unknown to the component.
 *  - metadata buffer modes are not supported on the decoder output port.
 */

namespace {

struct OrigFuncs {
    std::string name;
    bool isVideoDecoder;
    bool isVideoEncoder;
    int nativeBuffersIndex;     // of enableAndroidNativeBuffers, 0 if unknown
    bool nativeOutput;          // output port uses gralloc buffers
    OMX_ERRORTYPE (*GetParameter)(OMX_HANDLETYPE, OMX_INDEXTYPE, OMX_PTR);
    OMX_ERRORTYPE (*SetParameter)(OMX_HANDLETYPE, OMX_INDEXTYPE, OMX_PTR);
    OMX_ERRORTYPE (*SetConfig)(OMX_HANDLETYPE, OMX_INDEXTYPE, OMX_PTR);
    OMX_ERRORTYPE (*GetExtensionIndex)(OMX_HANDLETYPE, OMX_STRING, OMX_INDEXTYPE *);
};

std::mutex gLock;
std::map<OMX_HANDLETYPE, OrigFuncs> gComponents;
std::set<OMX_COMPONENTTYPE *> gOwn;        // those that don't come from Broadcom's library

struct OwnComponent {
    const char *name, *role;
    SoftOMXComponent *(*create)(const char *, const OMX_CALLBACKTYPE *, OMX_PTR,
                                OMX_COMPONENTTYPE **);
};

template <class T> SoftOMXComponent *create(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                            OMX_PTR appData, OMX_COMPONENTTYPE **component) {
    return new T(name, callbacks, appData, component);
}

const OwnComponent kOwn[] = {
    { H264DecoderComponent::kName, H264DecoderComponent::kRole, create<H264DecoderComponent> },
    { H264EncoderComponent::kName, H264EncoderComponent::kRole, create<H264EncoderComponent> },
};

const size_t kOwnCount = sizeof(kOwn) / sizeof(kOwn[0]);

const OwnComponent *findOwn(const char *name) {
    for (const OwnComponent &c : kOwn) {
        if (!strcmp(name, c.name)) {
            return &c;
        }
    }
    return NULL;
}

bool lookup(OMX_HANDLETYPE h, OrigFuncs *out) {
    std::lock_guard<std::mutex> l(gLock);
    auto it = gComponents.find(h);
    if (it == gComponents.end()) {
        return false;
    }
    *out = it->second;
    return true;
}

bool isVideoOutputDef(const OrigFuncs &o, const OMX_PARAM_PORTDEFINITIONTYPE *def) {
    return def->eDomain == OMX_PortDomainVideo && def->eDir == OMX_DirOutput && o.isVideoDecoder;
}

OMX_ERRORTYPE hookGetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR p) {
    OrigFuncs o;
    if (!lookup(h, &o)) {
        return OMX_ErrorInvalidComponent;
    }

    if ((int)idx == OMX_IndexParamConsumerUsageBits) {
        return OMX_ErrorUnsupportedIndex;
    }

    OMX_ERRORTYPE err = o.GetParameter(h, idx, p);

    if (idx == OMX_IndexParamVideoPortFormat) {
        OMX_VIDEO_PARAM_PORTFORMATTYPE *fmt = (OMX_VIDEO_PARAM_PORTFORMATTYPE *)p;
        if (err == OMX_ErrorBadParameter && fmt->nIndex > 0) {
            return OMX_ErrorNoMore;
        }
        if (err == OMX_ErrorNone && fmt->eColorFormat == OMX_COLOR_FormatYCbYCr) {
            fmt->eColorFormat = OMX_COLOR_FormatYUV420Planar;
        }
    } else if (idx == OMX_IndexParamPortDefinition && err == OMX_ErrorNone) {
        OMX_PARAM_PORTDEFINITIONTYPE *def = (OMX_PARAM_PORTDEFINITIONTYPE *)p;
        if (isVideoOutputDef(o, def)) {
            if (def->format.video.eColorFormat == OMX_COLOR_FormatYCbYCr
                    || def->format.video.eColorFormat == OMX_COLOR_FormatYUV420Planar) {
                // the native window wants a HAL format, everybody else an OMX one
                def->format.video.eColorFormat = o.nativeOutput
                        ? (OMX_COLOR_FORMATTYPE)HAL_PIXEL_FORMAT_YV12
                        : OMX_COLOR_FormatYUV420Planar;
            }
        } else if (def->eDomain == OMX_PortDomainVideo && o.isVideoEncoder
                && def->format.video.eColorFormat == OMX_COLOR_FormatYCbYCr) {
            def->format.video.eColorFormat = OMX_COLOR_FormatYUV420Planar;
        }
    }
    return err;
}

OMX_ERRORTYPE hookSetParameter(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR p) {
    OrigFuncs o;
    if (!lookup(h, &o)) {
        return OMX_ErrorInvalidComponent;
    }

    if (idx == OMX_IndexParamVideoPortFormat) {
        OMX_VIDEO_PARAM_PORTFORMATTYPE *fmt = (OMX_VIDEO_PARAM_PORTFORMATTYPE *)p;
        if (fmt->eColorFormat == OMX_COLOR_FormatYCbYCr
                || fmt->eColorFormat == (OMX_COLOR_FORMATTYPE)HAL_PIXEL_FORMAT_YV12) {
            fmt->eColorFormat = OMX_COLOR_FormatYUV420Planar;
        }
    } else if (idx == OMX_IndexParamPortDefinition) {
        OMX_PARAM_PORTDEFINITIONTYPE *def = (OMX_PARAM_PORTDEFINITIONTYPE *)p;
        if (def->eDomain == OMX_PortDomainVideo) {
            if (def->format.video.eColorFormat == OMX_COLOR_FormatYCbYCr
                    || def->format.video.eColorFormat == (OMX_COLOR_FORMATTYPE)HAL_PIXEL_FORMAT_YV12) {
                def->format.video.eColorFormat = OMX_COLOR_FormatYUV420Planar;
            }
        }
    }
    OMX_ERRORTYPE err = o.SetParameter(h, idx, p);

    if (err == OMX_ErrorNone && o.nativeBuffersIndex != 0 && (int)idx == o.nativeBuffersIndex) {
        const EnableAndroidNativeBuffersParams *params = (EnableAndroidNativeBuffersParams *)p;
        if (params->nPortIndex == 1 /* output */) {
            std::lock_guard<std::mutex> l(gLock);
            gComponents[h].nativeOutput = params->enable;
        }
    }
    return err;
}

OMX_ERRORTYPE hookSetConfig(OMX_HANDLETYPE h, OMX_INDEXTYPE idx, OMX_PTR p) {
    OrigFuncs o;
    if (!lookup(h, &o)) {
        return OMX_ErrorInvalidComponent;
    }
    if ((int)idx == OMX_IndexConfigPriority || (int)idx == OMX_IndexConfigOperatingRate) {
        // not supported by the component; these are only hints
        return OMX_ErrorNone;
    }
    return o.SetConfig(h, idx, p);
}

OMX_ERRORTYPE hookGetExtensionIndex(OMX_HANDLETYPE h, OMX_STRING name, OMX_INDEXTYPE *idx) {
    OrigFuncs o;
    if (!lookup(h, &o)) {
        return OMX_ErrorInvalidComponent;
    }
    if (o.isVideoDecoder && name != NULL
            && (strstr(name, "storeMetaDataInBuffers") != NULL
                || strstr(name, "storeANWBufferInMetadata") != NULL)) {
        // metadata mode on the decoder output port is broken on this hardware
        return OMX_ErrorUnsupportedIndex;
    }
    return o.GetExtensionIndex(h, name, idx);
}

void installHooks(const char *name, OMX_COMPONENTTYPE *c) {
    if (c == NULL || name == NULL || strncmp(name, "OMX.brcm.video.", 15) != 0) {
        return;
    }
    OrigFuncs o;
    o.name = name;
    o.isVideoDecoder = strstr(name, ".decoder") != NULL;
    o.isVideoEncoder = strstr(name, ".encoder") != NULL;
    o.nativeOutput = false;
    OMX_INDEXTYPE index;
    o.nativeBuffersIndex = c->GetExtensionIndex((OMX_HANDLETYPE)c,
            const_cast<OMX_STRING>("OMX.google.android.index.enableAndroidNativeBuffers"),
            &index) == OMX_ErrorNone ? (int)index : 0;
    o.GetParameter = c->GetParameter;
    o.SetParameter = c->SetParameter;
    o.SetConfig = c->SetConfig;
    o.GetExtensionIndex = c->GetExtensionIndex;
    {
        std::lock_guard<std::mutex> l(gLock);
        gComponents[(OMX_HANDLETYPE)c] = o;
    }
    c->GetParameter = hookGetParameter;
    c->SetParameter = hookSetParameter;
    c->SetConfig = hookSetConfig;
    c->GetExtensionIndex = hookGetExtensionIndex;
}

void removeHooks(OMX_COMPONENTTYPE *c) {
    std::lock_guard<std::mutex> l(gLock);
    auto it = gComponents.find((OMX_HANDLETYPE)c);
    if (it == gComponents.end()) {
        return;
    }
    // the component may still call itself while it is torn down
    c->GetParameter = it->second.GetParameter;
    c->SetParameter = it->second.SetParameter;
    c->SetConfig = it->second.SetConfig;
    c->GetExtensionIndex = it->second.GetExtensionIndex;
    gComponents.erase(it);
}

}  // namespace

OMXPluginBase *createOMXPlugin() {
    return new BrcmOMXPlugin;
}

BrcmOMXPlugin::BrcmOMXPlugin()
    : mLibHandle(dlopen("libBrcmOMX_Core.so", RTLD_NOW)),
      mInit(NULL),
      mDeinit(NULL),
      mComponentNameEnum(NULL),
      mGetHandle(NULL),
      mFreeHandle(NULL),
      mGetRolesOfComponentHandle(NULL) {
    if (mLibHandle != NULL) {
        mInit = (InitFunc)dlsym(mLibHandle, "OMX_Init");
        mDeinit = (DeinitFunc)dlsym(mLibHandle, "OMX_DeInit");

        mComponentNameEnum =
            (ComponentNameEnumFunc)dlsym(mLibHandle, "OMX_ComponentNameEnum");

        mGetHandle = (GetHandleFunc)dlsym(mLibHandle, "OMX_GetHandle");
        mFreeHandle = (FreeHandleFunc)dlsym(mLibHandle, "OMX_FreeHandle");

        mGetRolesOfComponentHandle =
            (GetRolesOfComponentFunc)dlsym(
                    mLibHandle, "OMX_GetRolesOfComponent");

        (*mInit)();

    }
}

BrcmOMXPlugin::~BrcmOMXPlugin() {
    if (mLibHandle != NULL) {
        (*mDeinit)();

        dlclose(mLibHandle);
        mLibHandle = NULL;
    }
}

OMX_ERRORTYPE BrcmOMXPlugin::makeComponentInstance(
        const char *name,
        const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData,
        OMX_COMPONENTTYPE **component) {
    if (const OwnComponent *c = findOwn(name)) {
        sp<SoftOMXComponent> codec = c->create(name, callbacks, appData, component);
        OMX_ERRORTYPE err = codec->initCheck();
        if (err != OMX_ErrorNone) {
            codec->prepareForDestruction();
            return err;
        }
        codec->incStrong(this);
        std::lock_guard<std::mutex> l(gLock);
        gOwn.insert(*component);
        return OMX_ErrorNone;
    }
    if (mLibHandle == NULL) {
        return OMX_ErrorUndefined;
    }

    OMX_ERRORTYPE err = (*mGetHandle)(
            reinterpret_cast<OMX_HANDLETYPE *>(component),
            const_cast<char *>(name),
            appData, const_cast<OMX_CALLBACKTYPE *>(callbacks));
    if (err == OMX_ErrorNone) {
        installHooks(name, *component);
    }
    return err;
}

OMX_ERRORTYPE BrcmOMXPlugin::destroyComponentInstance(
        OMX_COMPONENTTYPE *component) {
    bool own;
    {
        std::lock_guard<std::mutex> l(gLock);
        own = gOwn.erase(component);
    }
    if (own) {
        SoftOMXComponent *codec = (SoftOMXComponent *)component->pComponentPrivate;
        codec->prepareForDestruction();
        codec->decStrong(this);
        return OMX_ErrorNone;
    }
    if (mLibHandle == NULL) {
        return OMX_ErrorUndefined;
    }

    removeHooks(component);
    return (*mFreeHandle)(reinterpret_cast<OMX_HANDLETYPE *>(component));
}

OMX_ERRORTYPE BrcmOMXPlugin::enumerateComponents(
        OMX_STRING name,
        size_t size,
        OMX_U32 index) {
    if (index < kOwnCount) {
        strlcpy(name, kOwn[index].name, size);
        return OMX_ErrorNone;
    }
    index -= kOwnCount;
    if (mLibHandle == NULL) {
        return OMX_ErrorNoMore;
    }

    return (*mComponentNameEnum)(name, size, index);
}

OMX_ERRORTYPE BrcmOMXPlugin::getRolesOfComponent(
        const char *name,
        Vector<String8> *roles) {
    roles->clear();
    if (const OwnComponent *c = findOwn(name)) {
        roles->push(String8(c->role));
        return OMX_ErrorNone;
    }

    if (mLibHandle == NULL) {
        return OMX_ErrorUndefined;
    }

    OMX_U32 numRoles;
    OMX_ERRORTYPE err = (*mGetRolesOfComponentHandle)(
            const_cast<OMX_STRING>(name), &numRoles, NULL);

    if (err != OMX_ErrorNone) {
        return err;
    }

    if (numRoles > 0) {
        OMX_U8 **array = new OMX_U8 *[numRoles];
        for (OMX_U32 i = 0; i < numRoles; ++i) {
            array[i] = new OMX_U8[OMX_MAX_STRINGNAME_SIZE];
        }

        OMX_U32 numRoles2;
        err = (*mGetRolesOfComponentHandle)(
                const_cast<OMX_STRING>(name), &numRoles2, array);

        CHECK_EQ(err, OMX_ErrorNone);
        CHECK_EQ(numRoles, numRoles2);

        for (OMX_U32 i = 0; i < numRoles; ++i) {
            String8 s((const char *)array[i]);
            roles->push(s);

            delete[] array[i];
            array[i] = NULL;
        }

        delete[] array;
        array = NULL;
    }

    return OMX_ErrorNone;
}

}  // namespace android

