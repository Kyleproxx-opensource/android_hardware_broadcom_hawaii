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

#include "HawaiiOMXPlugin.h"

#include <string.h>

#include "H264EncoderComponent.h"
#include "VideoDecoderComponent.h"

namespace android {

namespace {

struct Component {
    const char *name, *role;
    SoftOMXComponent *(*create)(const char *, const OMX_CALLBACKTYPE *, OMX_PTR,
                                OMX_COMPONENTTYPE **);
};

template <class T> SoftOMXComponent *create(const char *name, const OMX_CALLBACKTYPE *callbacks,
                                            OMX_PTR appData, OMX_COMPONENTTYPE **component) {
    return new T(name, callbacks, appData, component);
}

const Component kComponents[] = {
    { H264DecoderComponent::kName, H264DecoderComponent::kRole, create<H264DecoderComponent> },
    { Mpeg4DecoderComponent::kName, Mpeg4DecoderComponent::kRole, create<Mpeg4DecoderComponent> },
    { H264EncoderComponent::kName, H264EncoderComponent::kRole, create<H264EncoderComponent> },
};

const Component *find(const char *name) {
    for (const Component &c : kComponents) {
        if (!strcmp(name, c.name)) {
            return &c;
        }
    }
    return NULL;
}

}  // namespace

OMXPluginBase *createOMXPlugin() {
    return new HawaiiOMXPlugin;
}

OMX_ERRORTYPE HawaiiOMXPlugin::makeComponentInstance(
        const char *name,
        const OMX_CALLBACKTYPE *callbacks,
        OMX_PTR appData,
        OMX_COMPONENTTYPE **component) {
    const Component *c = find(name);
    if (c == NULL) {
        return OMX_ErrorInvalidComponentName;
    }
    sp<SoftOMXComponent> codec = c->create(name, callbacks, appData, component);
    OMX_ERRORTYPE err = codec->initCheck();
    if (err != OMX_ErrorNone) {
        codec->prepareForDestruction();
        return err;
    }
    codec->incStrong(this);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE HawaiiOMXPlugin::destroyComponentInstance(
        OMX_COMPONENTTYPE *component) {
    SoftOMXComponent *codec = (SoftOMXComponent *)component->pComponentPrivate;
    codec->prepareForDestruction();
    codec->decStrong(this);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE HawaiiOMXPlugin::enumerateComponents(
        OMX_STRING name,
        size_t size,
        OMX_U32 index) {
    if (index >= sizeof(kComponents) / sizeof(kComponents[0])) {
        return OMX_ErrorNoMore;
    }
    strlcpy(name, kComponents[index].name, size);
    return OMX_ErrorNone;
}

OMX_ERRORTYPE HawaiiOMXPlugin::getRolesOfComponent(
        const char *name,
        Vector<String8> *roles) {
    roles->clear();
    const Component *c = find(name);
    if (c == NULL) {
        return OMX_ErrorInvalidComponentName;
    }
    roles->push(String8(c->role));
    return OMX_ErrorNone;
}

}  // namespace android
