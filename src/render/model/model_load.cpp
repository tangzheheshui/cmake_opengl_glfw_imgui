//
//  model_load.cpp -- Model 加载解析：LoadFile / 解析缓存 / 异步预解析（E5）
//  （运行时绘制/骨骼动画/属性见 model.cpp）
//
//  OpenglLearn
//  Created by liuhaifeng02 on 2024/1/3.
//

#include "log/LogMacros.h"
#include "model.h"
#include "RenderSystem.h"
#include "rhi/IRenderDevice.h"
#include "fs/FilePathUtil.h"
#include "Utf8IOSystem.h"
#include <chrono>
#include <future>
#include <iostream>
#include <filesystem>
#include <map>
#include <mutex>
#include <thread>
#include "core/math/math.h"
#include "stb_image.h"   // 解码内嵌压缩纹理（实现见 image.cpp 的 STB_IMAGE_IMPLEMENTATION）

// 合批前置：同文件模型解析缓存——Assimp 解析（CPU 最重的一段）每路径一次；
// 命中后 MeshData/材质/节点全部浅共享（shared_ptr），Mesh/MeshPass 对象仍
// 每模型独立（实例矩阵/骨骼状态/绘制 uniform 不受影响）。
// 注意：含骨骼动画的模型不入缓存（节点 matCur 是动画状态，浅共享会串扰）。
// E5：缓存值改为 shared_future——prefetchAsync 后台解析与主线程 LoadFile
// 经同一 future 汇合（先到先解析、后到等待）。
namespace {
struct CachedModelData {
    ModelData data;                                   // 材质/节点/动画/骨骼（浅共享）
    std::vector<std::shared_ptr<MeshData>> meshDatas; // 各 mesh 几何
    AABB localAabb;                                   // 局部包围盒（E3 剔除用，解析期算出）
};
std::mutex s_parseCacheMutex;
std::map<std::string, std::shared_future<std::shared_ptr<CachedModelData>>> s_parseFutures;

// 从一个解析完成的 Model 提取缓存内容
std::shared_ptr<CachedModelData> extractCache(const Model& parser) {
    auto cached = std::make_shared<CachedModelData>();
    cached->data = parser.getModelData();
    for (const auto& mesh : parser.getMeshes()) {
        if (auto md = mesh->meshData()) cached->meshDatas.push_back(md);
    }
    cached->localAabb = parser.getLocalAABB();
    return cached;
}

// 动画模型不能进缓存（节点 matCur 是每模型可变状态，浅共享会串扰）
bool isCachable(const CachedModelData& c) {
    return c.data.animation.nodeAnims.empty();
}
} // namespace

void Model::LoadFile(const std::string &path) {
    if (!m_filepath.empty()) {
        assert(0); // 不允许变更模型信息
        return;
    }
    m_filepath = engine::fs::pathFromUtf8(path).parent_path();

    // E5：从缓存/future 获取解析结果（prefetchAsync 预解析在此汇合——
    // 若后台解析未完成则短暂等待，已完成则立即返回）
    std::shared_ptr<CachedModelData> cached;
    std::shared_future<std::shared_ptr<CachedModelData>> pending;
    {
        std::lock_guard<std::mutex> lk(s_parseCacheMutex);
        auto it = s_parseFutures.find(path);
        if (it != s_parseFutures.end()) pending = it->second;
    }
    if (pending.valid()) {
        const auto t0 = std::chrono::steady_clock::now();
        cached = pending.get();   // 锁外等待后台解析（不阻塞其他路径的加载）
        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        const bool cachable = isCachable(*cached);
        {
            std::lock_guard<std::mutex> lk(s_parseCacheMutex);
            auto it = s_parseFutures.find(path);
            if (it != s_parseFutures.end()) {
                if (cachable) {
                    // 放回 ready future（后续 LoadFile 直接命中，不重复解析）
                    std::promise<std::shared_ptr<CachedModelData>> readyPr;
                    readyPr.set_value(cached);
                    it->second = readyPr.get_future().share();
                } else {
                    s_parseFutures.erase(it);   // 动画模型：仅本次使用，后续重解析
                }
            }
        }
        ENGINE_LOG_INFO("[MODEL] parse joined: %s (waited %lld ms, %zu meshes%s)",
                        path.c_str(), static_cast<long long>(ms), cached->meshDatas.size(),
                        cachable ? "" : ", animated not cached");
    }
    if (!cached) {
        // 同步解析路径（未预取）：解析；静态模型入缓存（ready future，供并发复用）
        auto parser = std::make_shared<Model>();
        parser->loadFileInternal(path);
        cached = extractCache(*parser);
        if (isCachable(*cached)) {
            std::lock_guard<std::mutex> lk(s_parseCacheMutex);
            std::promise<std::shared_ptr<CachedModelData>> readyPr;
            readyPr.set_value(cached);
            s_parseFutures[path] = readyPr.get_future().share();
            ENGINE_LOG_INFO("[MODEL] parsed sync & cached: %s (%zu meshes)",
                            path.c_str(), cached->meshDatas.size());
        } else {
            ENGINE_LOG_INFO("[MODEL] parsed sync (animated, not cached): %s", path.c_str());
        }
    }

    m_model_data = cached->data;   // 浅拷贝（内部全部 shared_ptr/vector）
    m_aabb = cached->localAabb;    // E3 剔除依赖：缓存/异步路径同样带回包围盒
    for (const auto& md : cached->meshDatas) {
        // 克隆 material：缓存共享 ModelData/MeshData，但材质是每对象状态
        //（PBR 参数/贴图各自独立，否则多个 Model 共享同一 material 会相互覆盖）
        auto mat = std::make_shared<Material>(*m_model_data.materials[md->index_material]);
        m_mesh.push_back(std::make_shared<Mesh>(md, mat));
    }
    m_animStart = std::chrono::steady_clock::now();
}

// E5：后台预解析（两端通用——去后端化后构造/解析全程纯 CPU，GPU 资源
// 仍在主线程绘制期经 RHI 惰性创建）。解析体 = 局部 Model 实例跑解析内核，
// 完成后经 future 交给主线程 LoadFile 汇合。
void Model::prefetchAsync(const std::string &path) {
    {
        std::lock_guard<std::mutex> lk(s_parseCacheMutex);
        if (s_parseFutures.count(path)) return;   // 已在队列
        std::promise<std::shared_ptr<CachedModelData>> pr;
        s_parseFutures[path] = pr.get_future().share();
        std::thread([path, pr = std::move(pr)]() mutable {
            const auto t0 = std::chrono::steady_clock::now();
            auto parser = std::make_shared<Model>();
            parser->loadFileInternal(path);
            auto cached = extractCache(*parser);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            const bool cachable = isCachable(*cached);
            ENGINE_LOG_INFO("[MODEL][async] parsed on background thread: %s (%lld ms, %zu meshes%s)",
                            path.c_str(), static_cast<long long>(ms), cached->meshDatas.size(),
                            cachable ? "" : ", animated not cached");
            pr.set_value(std::move(cached));
            if (!cachable) {
                // 动画模型：主线程若尚未取走也只会拿不到 future 而同步重解析，
                // 不会误共享（保证不入缓存）
                std::lock_guard<std::mutex> lk(s_parseCacheMutex);
                s_parseFutures.erase(path);
            }
        }).detach();
        ENGINE_LOG_INFO("[MODEL][async] prefetch queued: %s", path.c_str());
    }
}

// E5：解析内核（原 LoadFile 解析体；无缓存逻辑、不动 m_clock——
// 后台线程只允许 CPU 解析，Mesh/MeshPass 构造无 GL 调用，VK 模式安全）
void Model::loadFileInternal(const std::string &path) {
    // 材质纹理的相对路径基于模型文件目录（纯路径运算，后台线程安全）
    m_filepath = engine::fs::pathFromUtf8(path).parent_path();
    m_srcFile = path;   // 完整路径（内嵌纹理全局缓存 key 的唯一前缀）
    Assimp::Importer importer;
    importer.SetIOHandler(new engine::Utf8IOSystem());
    const aiScene* scene = importer.ReadFile(path, aiProcess_Triangulate | aiProcess_FlipUVs);

    if(!scene || scene->mFlags & AI_SCENE_FLAGS_INCOMPLETE || !scene->mRootNode)
    {
        ENGINE_LOG_ERROR("ASSIMP: %s", importer.GetErrorString());
        assert(0);
        return;
    }

    processTexture(scene);
    processMaterial(scene);
    processNode(scene->mRootNode, scene, nullptr);
    processAnimation(scene);

}

void Model::processTexture(const aiScene* scene) {
    if (!scene || !scene->HasTextures()) {
        return;
    }
    for (unsigned int i = 0; i < scene->mNumTextures; i++) {
        aiTexture *texture = scene->mTextures[i];
        if (!texture) {
            continue;
        }
        const auto name = std::string("*") + std::to_string(i);
        Texture tex;
        tex.name = name;

        if (texture->mHeight == 0) {
            // glTF/glb 内嵌纹理通常是压缩字节：mWidth=字节数，achFormatHint=jpg/png。
            // 之前只存了原始压缩字节且宽高=0，RHI 上传被跳过，模型就复用别的纹理单元
            // （cesiumman 贴成鸭子的图）。这里解码成 RGBA8 并补全 width/height/format。
            const unsigned char* buf = reinterpret_cast<const unsigned char*>(texture->pcData);
            int w = 0, h = 0, ch = 0;
            unsigned char* decoded = stbi_load_from_memory(
                buf, static_cast<int>(texture->mWidth), &w, &h, &ch, 4);
            if (decoded) {
                tex.width = w;
                tex.height = h;
                tex.format = 4;   // 强制 RGBA8
                auto pData = std::make_shared<std::vector<unsigned char>>();
                pData->assign(decoded, decoded + static_cast<size_t>(w) * h * 4);
                tex.data = std::move(pData);
                stbi_image_free(decoded);
            } else {
                ENGINE_LOG_WARN("[Model] 内嵌纹理解码失败 %s (%s)", name.c_str(),
                                texture->achFormatHint);
            }
        } else {
            // 未压缩内嵌像素（罕见）：mWidth/mHeight 是像素尺寸
            tex.width = static_cast<int>(texture->mWidth);
            tex.height = static_cast<int>(texture->mHeight);
            tex.format = 4;
            const unsigned char* buf = reinterpret_cast<const unsigned char*>(texture->pcData);
            auto pData = std::make_shared<std::vector<unsigned char>>();
            pData->assign(buf, buf + static_cast<size_t>(tex.width) * tex.height * 4);
            tex.data = std::move(pData);
        }
        m_model_data.map_image[name] = tex;
    }
}

void Model::processAnimation(const aiScene* scene) {
    if (!scene || !scene->HasAnimations()) {
        return;
    }
    for (unsigned int i = 0; i < scene->mNumAnimations; i++) {
        Animation animation;
        auto pAni = scene->mAnimations[i];
        animation.name = std::string(pAni->mName.data);
        animation.duration = pAni->mDuration;
        animation.ticksPerSecond = pAni->mTicksPerSecond;

        for(int j = 0; j < pAni->mNumChannels; j++) {
            auto channel = pAni->mChannels[j];
            NodeAnim nodeAni;
            nodeAni.name = channel->mNodeName.C_Str();
            // position
            for (int indexPos = 0; indexPos < channel->mNumPositionKeys; indexPos++) {
                KeyPosition key;
                key.timeStamp = channel->mPositionKeys[indexPos].mTime;
                key.position = AssimpGLMHelpers::GetGLMVec(channel->mPositionKeys[indexPos].mValue);
                nodeAni.positions.push_back(key);
            }

            for (int indexPos = 0; indexPos < channel->mNumRotationKeys; indexPos++) {
                KeyRotation key;
                key.timeStamp = channel->mRotationKeys[indexPos].mTime;
                key.qua = AssimpGLMHelpers::GetGLMQuat(channel->mRotationKeys[indexPos].mValue);
                nodeAni.rotations.push_back(key);
            }

            animation.nodeAnims.push_back(nodeAni);
        }
        // 引擎当前单片段播放：默认选名字含 walk 的片段（character_rigged 的走路），
        // 没有则回落第一个。多片段切换待后续扩展。
        std::string lower = animation.name;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const bool prefer = lower.find("walk") != std::string::npos;
        if (m_model_data.animation.nodeAnims.empty() || prefer) {
            m_model_data.animation = animation;
        }
        if (prefer) break;
    }
}

void Model::processMaterial(const aiScene* scene) {
    if (!scene || !scene->HasMaterials()) {
        return;
    }
    for (unsigned int i = 0; i < scene->mNumMaterials; i++) {
        aiMaterial *mat = scene->mMaterials[i];
        if (!mat) {
            continue;
        }
        std::shared_ptr<Material> tmpMat = std::make_shared<Material>();
        aiColor4D diffuse;
        aiColor4D specular;
        aiColor4D ambient;
        float shininess;
        float shininess_strength;
        
        if(AI_SUCCESS == aiGetMaterialColor(mat, AI_MATKEY_COLOR_DIFFUSE, &diffuse)) {
            tmpMat->diffuse = {diffuse.r, diffuse.g, diffuse.b, diffuse.a};
        }
           
        if(AI_SUCCESS == aiGetMaterialColor(mat, AI_MATKEY_COLOR_AMBIENT, &ambient)) {
            // 防止模型导出时，丢失ambient
            aiColor4D color(0.0, 0.0, 0.0, ambient.a);
            if (ambient == color) {
                tmpMat->ambient = tmpMat->diffuse;
            }
            else {
                tmpMat->ambient = {ambient.r, ambient.g, ambient.b, ambient.a};
            }
        }
        else {
            // glTF/glb 等格式根本不导出 ambient 属性（读取失败）：同样回退 diffuse。
            // 否则 Material 默认 ambient=0，光锥外区域只剩 ambient 项 → 模型纯黑剪影。
            tmpMat->ambient = tmpMat->diffuse;
        }
        
        if(AI_SUCCESS == aiGetMaterialColor(mat, AI_MATKEY_COLOR_SPECULAR, &specular)) {
            tmpMat->specular = {specular.r, specular.g, specular.b, specular.a};
        }
        
        if (AI_SUCCESS == aiGetMaterialFloat(mat, AI_MATKEY_SHININESS, &shininess)) {
            tmpMat->shininess = shininess;
        }
        
        if (AI_SUCCESS == aiGetMaterialFloat(mat, AI_MATKEY_SHININESS_STRENGTH, &shininess_strength)) {
            tmpMat->shininess_strength = shininess_strength;
        }
        
        // 1. diffuse maps
        std::vector<Texture> diffuseMaps = loadMaterialTextures(mat, aiTextureType_DIFFUSE, "texture_diffuse");
        tmpMat->textures.insert(tmpMat->textures.end(), diffuseMaps.begin(), diffuseMaps.end());
        // 2. specular maps
        std::vector<Texture> specularMaps = loadMaterialTextures(mat, aiTextureType_SPECULAR, "texture_specular");
        tmpMat->textures.insert(tmpMat->textures.end(), specularMaps.begin(), specularMaps.end());
        // 3. normal maps
        std::vector<Texture> normalMaps = loadMaterialTextures(mat, aiTextureType_HEIGHT, "texture_normal");
        tmpMat->textures.insert(tmpMat->textures.end(), normalMaps.begin(), normalMaps.end());
        // 4. height maps
        std::vector<Texture> heightMaps = loadMaterialTextures(mat, aiTextureType_AMBIENT, "texture_height");
        tmpMat->textures.insert(tmpMat->textures.end(), heightMaps.begin(), heightMaps.end());
        m_model_data.materials.push_back(tmpMat);
    }
}

void Model::processNode(aiNode* node, const aiScene* scene, std::shared_ptr<Node> nodeParent) {
    for(unsigned int i = 0; i < node->mNumMeshes; i++)
    {
        aiMesh* mesh = scene->mMeshes[node->mMeshes[i]];
        m_mesh.push_back(processMesh(mesh, scene));
    }
    
    if (!nodeParent) {
        nodeParent = std::make_shared<Node>();
    }
    nodeParent->name = node->mName.data;
    // printf("parserNode, nodeName = %s\n", nodeParent->name.c_str());
    nodeParent->transformation = AssimpGLMHelpers::ConvertMatrixToGLMFormat(node->mTransformation);
    nodeParent->child.reserve(node->mNumChildren);
    for(unsigned int i = 0; i < node->mNumChildren; i++)
    {
        nodeParent->child.push_back(std::make_shared<Node>());
    }
    
    m_model_data.nodes.push_back(nodeParent);
    for(unsigned int i = 0; i < node->mNumChildren; i++)
    {
        processNode(node->mChildren[i], scene, nodeParent->child.at(i));
    }
}

void Model::processBoneWeightForVertices(aiMesh *mesh, std::shared_ptr<MeshData> meshData, const aiScene* scene) {
    if (!mesh) {
        return;
    }
    (void)scene;   // offset 直接用 mOffsetMatrix，不再沿 aiNode 父链自算

    meshData->boneIDs.resize(meshData->positions.size(), glm::vec4(-1));
    meshData->weights.resize(meshData->positions.size());
    
    for (int boneIndex = 0; boneIndex < mesh->mNumBones; ++boneIndex)
    {
        int boneID = -1;
        std::string boneName = mesh->mBones[boneIndex]->mName.C_Str();
        if (m_model_data.mapBoneInfo.find(boneName) == m_model_data.mapBoneInfo.end())
        {
            BoneInfo newBoneInfo;
            newBoneInfo.index = m_BoneCounter;
            // offset = 文件的 inverse bind（bone->mOffsetMatrix）。这是蒙皮的标准
            // 逆绑定矩阵：glTF 里它相对 mesh 节点定义，内含 Z-up→Y-up 的轴置换
            // （cesiumman 的 Z_UP/Armature 两个根节点旋转 = P，烘焙在逆绑定里）。
            // 之前沿 aiNode 父链自算 inverse(world) 会丢掉这个 P，导致蒙皮后
            // 模型躺倒、动画完全变形。直接用 mOffsetMatrix 才对。
            aiBone* bone = mesh->mBones[boneIndex];
            glm::mat4 offset = AssimpGLMHelpers::ConvertMatrixToGLMFormat(bone->mOffsetMatrix);
            newBoneInfo.offset = offset;
            m_model_data.mapBoneInfo[boneName] = newBoneInfo;
            boneID = m_BoneCounter;
            m_BoneCounter++;
        }
        else
        {
            boneID = m_model_data.mapBoneInfo[boneName].index;
        }
        
        assert(boneID != -1);
        
        // printf("parser boneID, boneID = %d\n", boneID);
        
        int boneIDNew = boneID;
        auto weights = mesh->mBones[boneIndex]->mWeights;
        int numWeights = mesh->mBones[boneIndex]->mNumWeights;
        for (int weightIndex = 0; weightIndex < numWeights; ++weightIndex)
        {
            int vertexId = weights[weightIndex].mVertexId;
            float weight = weights[weightIndex].mWeight;
            assert(vertexId <= meshData->positions.size());
            glm::ivec4 &curBoneID = meshData->boneIDs[vertexId];
            glm::vec4 &curWeitht = meshData->weights[vertexId];
            // printf("parser vertex, vertexId = %d, weight = %f\n", vertexId, weight);
            if (curBoneID.x == -1) {
                curBoneID.x = boneIDNew;
                curWeitht.x = weight;
            } else if (curBoneID.y == -1) {
                curBoneID.y = boneIDNew;
                curWeitht.y = weight;
            } else if (curBoneID.z == -1) {
                curBoneID.z = boneIDNew;
                curWeitht.z = weight;
            } else if (curBoneID.w == -1) {
                curBoneID.w = boneIDNew;
                curWeitht.w = weight;
            }
        }
    }
}

std::shared_ptr<Mesh> Model::processMesh(aiMesh *mesh, const aiScene *scene) {
    std::shared_ptr<MeshData> meshData = std::make_shared<MeshData>();
    int numVertices = mesh->mNumVertices;
    meshData->positions.reserve(numVertices);
    meshData->normals.reserve(numVertices);
    meshData->coords.reserve(numVertices);
  
    for(unsigned int i = 0; i < mesh->mNumVertices; i++) {
        // positions
        float x = mesh->mVertices[i].x;
        float y = mesh->mVertices[i].y;
        float z = mesh->mVertices[i].z;
        
        m_aabb.setMinX(std::min(x, m_aabb.getMinX()));
        m_aabb.setMinY(std::min(y, m_aabb.getMinY()));
        m_aabb.setMinZ(std::min(z, m_aabb.getMinZ()));
        m_aabb.setMaxX(std::max(x, m_aabb.getMaxX()));
        m_aabb.setMaxY(std::max(y, m_aabb.getMaxY()));
        m_aabb.setMaxZ(std::max(z, m_aabb.getMaxZ()));
        
        meshData->positions.push_back(AssimpGLMHelpers::GetGLMVec(mesh->mVertices[i]));
        
        // normals
        if (mesh->HasNormals())
        {
            meshData->normals.push_back(AssimpGLMHelpers::GetGLMVec(mesh->mNormals[i]));
        }
        
        // vertex colors（COLOR_0；glTF 经 Assimp 进 mColors[0]，线性色）
        if (mesh->mColors[0]) {
            meshData->colors.push_back({mesh->mColors[0][i].r,
                                        mesh->mColors[0][i].g,
                                        mesh->mColors[0][i].b});
        }

        // texture coordinates
        if(mesh->mTextureCoords[0]) // does the mesh contain texture coordinates?
        {
            x = mesh->mTextureCoords[0][i].x; 
            y = mesh->mTextureCoords[0][i].y;
            meshData->coords.push_back({x, y});
            
            // tangent
            if (mesh->mTangents) {
                x = mesh->mTangents[i].x;
                y = mesh->mTangents[i].y;
                z = mesh->mTangents[i].z;
                meshData->tangents.push_back({x, y, z});
            }
            
            // bitangent
            if (mesh->mBitangents) {
                x = mesh->mBitangents[i].x;
                y = mesh->mBitangents[i].y;
                z = mesh->mBitangents[i].z;
                meshData->bitTangents.push_back({x, y, z});
            }
        }
    }
    // now wak through each of the mesh's faces (a face is a mesh its triangle) and retrieve the corresponding vertex indices.
    for(unsigned int i = 0; i < mesh->mNumFaces; i++)
    {
        aiFace face = mesh->mFaces[i];
        // retrieve all indices of the face and store them in the indices vector
        for(unsigned int j = 0; j < face.mNumIndices; j++)
            meshData->indices.push_back(face.mIndices[j]);        
    }
    
    // 材质索引
    meshData->index_material = mesh->mMaterialIndex;

    processBoneWeightForVertices(mesh, meshData, scene);
    
    auto pMesh = std::make_shared<Mesh>(meshData, m_model_data.materials[mesh->mMaterialIndex]);
    return pMesh;
}

std::vector<Texture> Model::loadMaterialTextures(aiMaterial *mat, aiTextureType type, std::string typeName) {
    std::vector<Texture> textures;
    for(unsigned int i = 0; i < mat->GetTextureCount(type); i++)
    {
        aiString str;
        mat->GetTexture(type, i, &str);
        std::string filename = str.C_Str();
        
        auto iterCache = m_map_tempTexture.find(filename);
        if (iterCache != m_map_tempTexture.end()) {
            textures.push_back(iterCache->second);
            continue;
        }
        
        Texture texture;
        texture.name = typeName + std::to_string(i);
        
        //std::cout << "model materail tex name = " << filename << ", typeName = " << texture.name << std::endl;
        auto iter = m_model_data.map_image.find(filename);
        if (iter != m_model_data.map_image.end()) {
            // 从内存中获取（已解码的 RGBA + 尺寸）
            texture.data   = iter->second.data;
            texture.width  = iter->second.width;
            texture.height = iter->second.height;
            texture.format = iter->second.format;
            // 全局纹理缓存按 filepath 共享；内嵌纹理没有真实路径，
            // 用「模型文件路径::embedded::*序号」当唯一 key，避免不同模型的内嵌纹理撞车
            texture.filepath = m_srcFile + "::embedded::" + filename;
        }
        else {
            size_t pos = filename.find_last_of('\\');
            if (pos == std::string::npos) {
                pos = filename.find_last_of('/');
            }
            auto name = filename.substr(pos+1, filename.length() - pos);
            texture.filepath = engine::fs::utf8FromPath(m_filepath / name);
        }
        m_map_tempTexture[filename] = texture;
        textures.push_back(texture);
    }
    return textures;
}

void Model::genMesh() {
    
}

