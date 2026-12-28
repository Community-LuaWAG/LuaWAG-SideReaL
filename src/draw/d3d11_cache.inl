namespace fs = std::filesystem;

struct shader_cache {
    static constexpr UINT version = 1;
    static constexpr UINT flags = D3DCOMPILE_ENABLE_STRICTNESS;

    struct header {
        UINT magic = 0x43474157; // WAGC
        UINT format = version;
        sha256_digest key{};
        UINT length = 0;
        sha256_digest checksum{};
    };
    static_assert(sizeof(header) == 76);

    struct shader {
        fs::path path;
        header info;
        ComPtr<ID3DBlob> code;
        bool hit = false;

        std::string_view bytes() const {
            return {static_cast<const char*>(code->GetBufferPointer()), code->GetBufferSize()};
        }

        // 创建对象（包括光照阶段间匹配）全部成功后才发布。
        void publish() {
            if (hit || path.empty()) return;
            const auto data = bytes();
            info.length = static_cast<UINT>(data.size());
            info.checksum = sha256(data);
            auto temp = path;
            temp += L"." + std::to_wstring(GetCurrentProcessId()) + L"." +
                    std::to_wstring(GetCurrentThreadId()) + L".tmp";
            std::ofstream out(temp, std::ios::binary);
            if (!out) return;
            out.write(reinterpret_cast<const char*>(&info), sizeof(info));
            out.write(data.data(), info.length);
            out.close();
            if (!out || !MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
                DeleteFileW(temp.c_str());
        }
    };

    static fs::path directory() {
        const auto* setting = _wgetenv(L"WAG_D3D11_SHADER_CACHE");
        if (setting && std::wstring_view(setting) == L"0") return {};
        fs::path dir;
        if (setting && *setting && std::wstring_view(setting) != L"1") {
            dir = setting;
        } else {
            const auto* local = _wgetenv(L"LOCALAPPDATA");
            if (!local || !*local) return {};
            dir = fs::path(local) / L"LuaWAG" / L"d3d11_cache";
        }
        std::error_code ec;
        fs::create_directories(dir, ec);
        return ec ? fs::path{} : dir;
    }

    const fs::path root = directory();
    const bool trace = SDL_getenv("WAG_D3D11_CACHE_LOG") != nullptr;
    decltype(&D3DCompile) compile;
    decltype(&D3DCreateBlob) create_blob;
    std::string prefix;

    explicit shader_cache(const system_module& compiler)
        : compile(compiler.function<decltype(compile)>("D3DCompile")),
          create_blob(compiler.function<decltype(create_blob)>("D3DCreateBlob")) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(compiler.handle);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(
            reinterpret_cast<const char*>(dos) + dos->e_lfanew);
        prefix = std::to_string(version) + ":" + std::to_string(nt->FileHeader.TimeDateStamp) +
                 ":" + std::to_string(nt->OptionalHeader.SizeOfImage) + ":" + std::to_string(flags) + ":";
    }

    bool read(shader& result) const {
        std::ifstream in(result.path, std::ios::binary | std::ios::ate);
        if (!in) return false;
        const auto length = in.tellg();
        in.seekg(0);
        header h;
        if (!in.read(reinterpret_cast<char*>(&h), sizeof(h)) ||
            h.magic != result.info.magic || h.format != version || h.key != result.info.key ||
            h.length < 32 || h.length > 64 * 1024 * 1024 ||
            length != std::streamoff(sizeof(h) + h.length)) return false;
        if (FAILED(create_blob(h.length, &result.code))) return false;
        auto* data = static_cast<char*>(result.code->GetBufferPointer());
        return in.read(data, h.length) && result.bytes().starts_with("DXBC") &&
               sha256(result.bytes()) == h.checksum;
    }

    HRESULT load(shader& result, std::string_view source, const char* path, const char* entry,
                 const char* profile, ComPtr<ID3DBlob>& errors, bool fresh = false) const {
        if (!root.empty() && !fresh) {
            const auto digest = sha256(source);
            std::string input = prefix + entry + ":" + profile + ":";
            input.append(reinterpret_cast<const char*>(digest.data()), digest.size());
            result.info.key = sha256(input);
            constexpr char digits[] = "0123456789abcdef";
            std::string name;
            for (auto byte : result.info.key) {
                name += digits[byte >> 4];
                name += digits[byte & 15];
            }
            result.path = root / (name + ".dxbc");
            result.hit = read(result);
        }
        if (trace) log::record("D3D11", fresh ? "DXBC rejected" : result.hit ? "DXBC hit" : "DXBC miss",
                               std::string(entry) + " " + profile + " " + path);
        if (!fresh && result.hit) return S_OK;
        result.hit = false;
        return compile(source.data(), source.size(), path, nullptr, nullptr, entry, profile,
                       flags, 0, &result.code, &errors);
    }

    template<class Create>
    HRESULT build(std::string_view source, const char* path, const char* entry, const char* profile,
                  ComPtr<ID3DBlob>& errors, Create create) const {
        shader result;
        auto hr = load(result, source, path, entry, profile, errors);
        if (SUCCEEDED(hr)) hr = create(result.bytes());
        if (FAILED(hr) && result.hit) {
            hr = load(result, source, path, entry, profile, errors, true);
            if (SUCCEEDED(hr)) hr = create(result.bytes());
        }
        if (SUCCEEDED(hr)) result.publish();
        return hr;
    }
};
