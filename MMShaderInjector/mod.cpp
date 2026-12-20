// MMShaderInjector - mod.cpp (versao corrigida + log de perfil dos shaders)
//
// Mudancas em relacao ao original:
//  1) Em Debug, o log passa a escrever uma linha "INFO fragment_HASH ..." por shader, com o tamanho,
//     o numero de instrucoes e os slots usados (b = cbuffer, s = sampler, t = textura) com seus nomes.
//     Isso permite achar qual hash e o toon de personagem.
//  2) Corrigido: o buffer de uniforms era guardado com o ponteiro do shader ANTES dele ser criado.
//  3) Corrigido: se o .cso nao existia, a funcao nao retornava nada (crash). Agora cai no shader original.
//  4) Corrigido: chaves ausentes no config.toml (filename, uniform_buffer_size...) nao derrubam mais o jogo.
//  5) "uniforms" agora e opcional no config.toml.
//  6) Debug: tecla F10 grava usage.txt com os shaders realmente usados na tela desde o ultimo F10.
#include "pch.h"
#include <d3d11.h>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include "detours.h"
#include "Helpers.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "toml.hpp"
#include <map>
#include <set>
#include <vector>
#include <string>
#include <sys/stat.h>
#include <mutex>
#include <algorithm>

char dllBasePath[256];

FILE* logfile;
toml::table config;

std::map<ID3D11PixelShader*, std::string> shaderMap;
std::map<ID3D11PixelShader*, ID3D11Buffer*> shaderUniformBufferMap;
std::mutex shaderMutex;   // o jogo cria shaders em outra thread enquanto desenha

#ifdef _DEBUG
// Uso real dos shaders (tecla F10 grava usage.txt)
struct ShaderUsage { std::string key; unsigned bytes; unsigned long long count; };
std::map<ID3D11PixelShader*, ShaderUsage> shaderUsageMap;
static void DumpUsage() {
    std::vector<ShaderUsage> list;
    for (auto& kv : shaderUsageMap) if (kv.second.count > 0) list.push_back(kv.second);
    std::sort(list.begin(), list.end(), [](const ShaderUsage& a, const ShaderUsage& b) { return a.count > b.count; });
    FILE* f = fopen("./usage.txt", "w");
    if (!f) return;
    fprintf(f, "Shaders usados desde o ultimo F10 (hash, bytes, vezes que foi ativado)\n");
    for (auto& u : list) fprintf(f, "%s bytes=%u usos=%llu\n", u.key.c_str(), u.bytes, u.count);
    fclose(f);
    for (auto& kv : shaderUsageMap) kv.second.count = 0;
    if (logfile) { fprintf(logfile, "F10: usage.txt gravado (%d shaders)\n", (int)list.size()); fflush(logfile); }
}
#endif

// ---------------------------------------------------------------------------------------------
// Log de perfil (somente Debug)
// ---------------------------------------------------------------------------------------------
typedef HRESULT(WINAPI* D3DReflectFn)(LPCVOID, SIZE_T, REFIID, void**);

static void LogShaderInfo(const char* key, const void* code, SIZE_T len, bool isPixel) {
#ifdef _DEBUG
    static std::set<std::string> seen;
    if (!logfile) return;
    if (!seen.insert(key).second) return;

    static HMODULE compilerModule = LoadLibraryA("d3dcompiler_47.dll");
    static D3DReflectFn reflectFn = compilerModule ? (D3DReflectFn)GetProcAddress(compilerModule, "D3DReflect") : nullptr;

    fprintf(logfile, "INFO %s bytes=%u", key, (unsigned)len);
    if (reflectFn) {
        ID3D11ShaderReflection* refl = nullptr;
        if (SUCCEEDED(reflectFn(code, len, __uuidof(ID3D11ShaderReflection), (void**)&refl)) && refl) {
            D3D11_SHADER_DESC sd;
            if (SUCCEEDED(refl->GetDesc(&sd))) {
                fprintf(logfile, " instr=%u res=[", sd.InstructionCount);
                for (UINT i = 0; i < sd.BoundResources; i++) {
                    D3D11_SHADER_INPUT_BIND_DESC bd;
                    if (SUCCEEDED(refl->GetResourceBindingDesc(i, &bd))) {
                        const char* kind = (bd.Type == D3D_SIT_CBUFFER) ? "b" : (bd.Type == D3D_SIT_SAMPLER) ? "s" : "t";
                        fprintf(logfile, "%s%u:%s ", kind, bd.BindPoint, bd.Name ? bd.Name : "?");
                    }
                }
                fprintf(logfile, "]");
            }
            refl->Release();
        }
        else {
            fprintf(logfile, " noreflect");
        }
    }
    fprintf(logfile, "%s\n", isPixel ? " type=pixel" : " type=vertex");
    fflush(logfile);
#endif
}

// ---------------------------------------------------------------------------------------------
// Utilitarios
// ---------------------------------------------------------------------------------------------
static void MakeHashKey(char* out, const char* prefix, const void* bytecode) {
    const unsigned char* h = (const unsigned char*)bytecode + 4;
    sprintf(out, "%s_%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X", prefix,
        h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11], h[12], h[13], h[14], h[15]);
}

// Le um .cso de <pasta>/Shader/cso/<nome>. Devolve true e preenche 'data' se der certo.
static bool LoadCso(const std::string& fileName, std::vector<char>& data) {
    char pathBuf[512] = { '\0' };
    sprintf(pathBuf, "%s/Shader/cso/%s", dllBasePath, fileName.c_str());
    struct stat csoStat;
    if (stat(pathBuf, &csoStat) != 0 || csoStat.st_size <= 0) {
#ifdef _DEBUG
        fprintf(logfile, "ERRO: nao achei o arquivo %s\n", pathBuf);
        fflush(logfile);
#endif
        return false;
    }
    FILE* f = fopen(pathBuf, "rb");
    if (!f) return false;
    data.resize((size_t)csoStat.st_size);
    size_t n = fread(data.data(), 1, data.size(), f);
    fclose(f);
    if (n != data.size()) return false;
#ifdef _DEBUG
    fprintf(logfile, "Carregado %s (%d bytes)\n", pathBuf, (int)csoStat.st_size);
    fflush(logfile);
#endif
    return true;
}

static bool NodeToDouble(const toml::node& n, double& out) {
    if (auto f = n.value<double>()) { out = *f; return true; }
    if (auto i = n.value<int64_t>()) { out = (double)*i; return true; }
    return false;
}

// Monta o buffer de constantes (slot b8) a partir da tabela do config.toml.
static ID3D11Buffer* BuildUniformBuffer(ID3D11Device* device, const toml::table& shader) {
    int requested = shader["uniform_buffer_size"].value_or(0);
    if (requested <= 0) return nullptr;
    const toml::array* uniforms = shader["uniforms"].as_array();

    UINT size = ((UINT)requested + 15u) & ~15u;   // CreateBuffer exige multiplo de 16
    std::vector<uint8_t> buffer(size, 0);

    if (uniforms) {
        for (const auto& node : *uniforms) {
            const toml::table* u = node.as_table();
            if (!u) continue;
            int count = (*u)["size"].value_or(4);
            int offset = (*u)["offset"].value_or(0);
            std::string dataType = (*u)["data_type"].value_or(std::string("float"));
            const toml::array* values = (*u)["values"].as_array();
            if (!values) continue;
            for (int i = 0; i < 4 && i < count; i++) {
                size_t pos = (size_t)offset * 16 + (size_t)i * 4;
                if (pos + 4 > buffer.size() || (size_t)i >= values->size()) break;
                double d = 0.0;
                NodeToDouble(*values->get(i), d);
                if (dataType == "int") { int v = (int)d; memcpy(&buffer[pos], &v, 4); }
                else if (dataType == "uint") { unsigned int v = (unsigned int)(int)d; memcpy(&buffer[pos], &v, 4); }
                else { float v = (float)d; memcpy(&buffer[pos], &v, 4); }
            }
        }
    }

    D3D11_BUFFER_DESC desc;
    memset(&desc, 0, sizeof(desc));
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    D3D11_SUBRESOURCE_DATA init;
    memset(&init, 0, sizeof(init));
    init.pSysMem = buffer.data();

    ID3D11Buffer* result = nullptr;
    if (FAILED(device->CreateBuffer(&desc, &init, &result))) return nullptr;
    return result;
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------
VTABLE_HOOK(HRESULT, STDMETHODCALLTYPE, ID3D11Device, CreatePixelShader, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11PixelShader** ppPixelShader) {
    char hashStrBuf[64] = { '\0' };
    MakeHashKey(hashStrBuf, "fragment", pShaderBytecode);
    LogShaderInfo(hashStrBuf, pShaderBytecode, BytecodeLength, true);

    const toml::table* shader = config[hashStrBuf].as_table();
    if (shader) {
        std::string fileName = (*shader)["filename"].value_or(std::string(""));
        std::vector<char> cso;
        if (!fileName.empty() && LoadCso(fileName, cso)) {
            HRESULT res = originalID3D11DeviceCreatePixelShader(This, cso.data(), cso.size(), pClassLinkage, ppPixelShader);
            if (SUCCEEDED(res) && ppPixelShader && *ppPixelShader) {
                ID3D11Buffer* cb = BuildUniformBuffer(This, *shader);
                std::lock_guard<std::mutex> lock(shaderMutex);
                shaderMap[*ppPixelShader] = hashStrBuf;
                if (cb) shaderUniformBufferMap[*ppPixelShader] = cb;
#ifdef _DEBUG
                shaderUsageMap[*ppPixelShader] = ShaderUsage{ std::string(hashStrBuf) + " (SUBSTITUIDO)", (unsigned)cso.size(), 0 };
#endif
#ifdef _DEBUG
                fprintf(logfile, "SUBSTITUIDO %s -> %s\n", hashStrBuf, fileName.c_str());
                fflush(logfile);
#endif
                return res;
            }
#ifdef _DEBUG
            fprintf(logfile, "ERRO: o jogo recusou o .cso de %s (HRESULT %x). Usando o shader original.\n", hashStrBuf, (unsigned)res);
            fflush(logfile);
#endif
        }
    }
    HRESULT origRes = originalID3D11DeviceCreatePixelShader(This, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
#ifdef _DEBUG
    if (SUCCEEDED(origRes) && ppPixelShader && *ppPixelShader) {
        std::lock_guard<std::mutex> lock(shaderMutex);
        shaderUsageMap[*ppPixelShader] = ShaderUsage{ std::string(hashStrBuf), (unsigned)BytecodeLength, 0 };
    }
#endif
    return origRes;
}

VTABLE_HOOK(HRESULT, STDMETHODCALLTYPE, ID3D11Device, CreateVertexShader, const void* pShaderBytecode, SIZE_T BytecodeLength, ID3D11ClassLinkage* pClassLinkage, ID3D11VertexShader** ppVertexShader) {
    char hashStrBuf[64] = { '\0' };
    MakeHashKey(hashStrBuf, "vertex", pShaderBytecode);
    LogShaderInfo(hashStrBuf, pShaderBytecode, BytecodeLength, false);

    std::string fileName = config[hashStrBuf].value_or(std::string(""));
    std::vector<char> cso;
    if (!fileName.empty() && LoadCso(fileName, cso)) {
        HRESULT res = originalID3D11DeviceCreateVertexShader(This, cso.data(), cso.size(), pClassLinkage, ppVertexShader);
        if (SUCCEEDED(res)) return res;
    }
    return originalID3D11DeviceCreateVertexShader(This, pShaderBytecode, BytecodeLength, pClassLinkage, ppVertexShader);
}

VTABLE_HOOK(void, STDMETHODCALLTYPE, ID3D11DeviceContext, PSSetShader, ID3D11PixelShader* pPixelShader, ID3D11ClassInstance* const* ppClassInstances, UINT NumClassInstances) {
    originalID3D11DeviceContextPSSetShader(This, pPixelShader, ppClassInstances, NumClassInstances);
    if (pPixelShader) {
        ID3D11Buffer* cb = nullptr;
        {
            std::lock_guard<std::mutex> lock(shaderMutex);
            auto it = shaderUniformBufferMap.find(pPixelShader);
            if (it != shaderUniformBufferMap.end()) cb = it->second;
#ifdef _DEBUG
            auto us = shaderUsageMap.find(pPixelShader);
            if (us != shaderUsageMap.end()) us->second.count++;
#endif
        }
        if (cb) This->PSSetConstantBuffers(8, 1, &cb);
    }
#ifdef _DEBUG
    static bool f10WasDown = false;
    bool f10Down = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;
    if (f10Down && !f10WasDown) {
        std::lock_guard<std::mutex> lock(shaderMutex);
        DumpUsage();
    }
    f10WasDown = f10Down;
#endif
}

extern "C" void __declspec(dllexport) Init() {
    config = toml::parse_file("config.toml");
#ifdef _DEBUG
    logfile = fopen("./logfile.txt", "w");
#endif

    GetCurrentDirectoryA(256, dllBasePath);
}

extern "C" void __declspec(dllexport) D3DInit(IDXGISwapChain* swapChain, ID3D11Device* device, ID3D11DeviceContext* deviceContext) {
    INSTALL_VTABLE_HOOK(ID3D11Device, device, CreateVertexShader, 12);
    INSTALL_VTABLE_HOOK(ID3D11Device, device, CreatePixelShader, 15);
    INSTALL_VTABLE_HOOK(ID3D11DeviceContext, deviceContext, PSSetShader, 9);
}
