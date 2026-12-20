#pragma once

#include "vk/renderer.hpp"

#include <cstring>
#include <vector>

// Model UBO packing and mesh set layout, shared by the core renderer and the resource TU.
inline ModelUbo packModel(const Mat4& model, const V3& baseColor, float metallic, float roughness, const V3& emissive,
                   float baseAlpha, float alphaCutoff, float alphaMode, const V3& ssssWeight, float refraction,
                   float ior, float normalScale, float ssssScale, float ssssSplit, const V2& uvOffset = V2{0.0f, 0.0f},
                   const V2& uvScale = V2{1.0f, 1.0f}, float uvRotation = 0.0f) {
    ModelUbo mb{};
    std::memcpy(mb.model, &model, 64);
    mb.baseColor[0] = baseColor.x;
    mb.baseColor[1] = baseColor.y;
    mb.baseColor[2] = baseColor.z;
    mb.metallic = metallic;
    mb.roughness = roughness;
    mb.baseAlpha = baseAlpha;
    mb.alphaCutoff = alphaCutoff;
    mb.alphaMode = alphaMode;
    mb.emissive[0] = emissive.x;
    mb.emissive[1] = emissive.y;
    mb.emissive[2] = emissive.z;
    mb.ssssWeight[0] = ssssWeight.x;
    mb.ssssWeight[1] = ssssWeight.y;
    mb.ssssWeight[2] = ssssWeight.z;
    mb.refraction = refraction;
    mb.ior = ior;
    mb.normalScale = normalScale;
    mb.ssssScale = ssssScale;
    mb.ssssSplit = ssssSplit;
    mb.uvOffset[0] = uvOffset.x;
    mb.uvOffset[1] = uvOffset.y;
    mb.uvScale[0] = uvScale.x;
    mb.uvScale[1] = uvScale.y;
    mb.uvRotation = uvRotation;
    return mb;
}


inline std::vector<VkDescriptorSetLayoutBinding> meshBinds() {
    return {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {3, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
        {4, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT}, // posPrev (soft-body interpolation)
        // Per-instance model matrices (std430 mat4[]). Every draw item has at least one; see InstancedMesh.
        // Buffer bindings must stay ahead of the image ones: vkMakeSet() pairs bufs[i] with binds[i].
        {19, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {9, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {10, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {11, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {14, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {16, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // transmission weight
        {12, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {13, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {2, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {15, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},
        {17, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT}, // cascaded sun shadow
        {18, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT},         // sun params + cascades
    };
}

