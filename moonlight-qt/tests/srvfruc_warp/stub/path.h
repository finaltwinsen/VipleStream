// 測試用的最小替身：Path::readDataFile() 從指定的目錄讀 .fxc
#pragma once
#include <cstdio>
#include <string>
#include <vector>

class QByteArray {
public:
    const char* constData() const { return m_Data.data(); }
    size_t size() const { return m_Data.size(); }
    bool isEmpty() const { return m_Data.empty(); }
    std::vector<char> m_Data;
};

extern std::string g_ShaderDir;

class Path {
public:
    static QByteArray readDataFile(const char* name)
    {
        QByteArray out;
        std::FILE* f = nullptr;
        if (fopen_s(&f, (g_ShaderDir + "/" + name).c_str(), "rb") == 0 && f) {
            std::fseek(f, 0, SEEK_END);
            out.m_Data.resize((size_t)std::ftell(f));
            std::fseek(f, 0, SEEK_SET);
            if (std::fread(out.m_Data.data(), 1, out.m_Data.size(), f) != out.m_Data.size()) {
                out.m_Data.clear();
            }
            std::fclose(f);
        }
        return out;
    }
};
