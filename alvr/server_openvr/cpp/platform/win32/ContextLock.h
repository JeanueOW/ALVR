#pragma once
#include <d3d11_4.h>

class ContextLock {
public:
    explicit ContextLock(ID3D11Multithread* context)
        : m_context(context) {
        if (m_context)
            m_context->Enter();
    }
    ContextLock(const ContextLock&) = delete;
    ContextLock& operator=(const ContextLock&) = delete;
    ~ContextLock() { Unlock(); }
    ID3D11Multithread* Unlock() {
        auto* context = m_context;
        if (context)
            context->Leave();
        m_context = nullptr;
        return context;
    }

private:
    ID3D11Multithread* m_context;
};
