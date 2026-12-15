// W3 build-only stand-in for ATL's atlbase.h (NOT OpenComposite code, NOT a patch to it).
// This dev machine's VS BuildTools has no ATL component and installing system software is not allowed,
// so only what OpenComposite uses is provided: CComPtr / CComQIPtr (compositor.h, dx10compositor, VRKeyboard),
// plus the headers the real atlbase.h drags in transitively that OC relies on (shlwapi for PathStripPathA,
// <chrono> for std::chrono_literals in XrHMD.cpp). Kept ASCII-only on purpose (cp950 compiler codepage).
#ifndef W3_ATLBASE_SHIM_H
#define W3_ATLBASE_SHIM_H
#include <windows.h>
#include <unknwn.h>
#include <shlwapi.h>
#include <cassert>
#include <chrono>
#include <cstddef>
#pragma comment(lib, "shlwapi.lib")

template <class T>
class CComPtr {
public:
	T* p = nullptr;
	CComPtr() noexcept = default;
	CComPtr(std::nullptr_t) noexcept {}
	CComPtr(T* lp) noexcept : p(lp) { if (p) p->AddRef(); }
	CComPtr(const CComPtr& o) noexcept : p(o.p) { if (p) p->AddRef(); }
	CComPtr(CComPtr&& o) noexcept : p(o.p) { o.p = nullptr; }
	~CComPtr() { if (p) p->Release(); }
	CComPtr& operator=(T* lp) noexcept { if (lp) lp->AddRef(); if (p) p->Release(); p = lp; return *this; }
	CComPtr& operator=(const CComPtr& o) noexcept { return *this = o.p; }
	CComPtr& operator=(CComPtr&& o) noexcept { if (this != &o) { if (p) p->Release(); p = o.p; o.p = nullptr; } return *this; }
	CComPtr& operator=(std::nullptr_t) noexcept { Release(); return *this; }
	operator T*() const noexcept { return p; }
	T* operator->() const noexcept { assert(p); return p; }
	T& operator*() const noexcept { return *p; }
	T** operator&() noexcept { assert(!p); return &p; }
	void Release() noexcept { T* t = p; if (t) { p = nullptr; t->Release(); } }
	void Attach(T* lp) noexcept { if (p) p->Release(); p = lp; }
	T* Detach() noexcept { T* t = p; p = nullptr; return t; }
	bool operator!() const noexcept { return !p; }
};

template <class T>
class CComQIPtr : public CComPtr<T> {
public:
	CComQIPtr() noexcept = default;
	CComQIPtr(std::nullptr_t) noexcept {}
	CComQIPtr(T* lp) noexcept : CComPtr<T>(lp) {}
	CComQIPtr(const CComQIPtr& o) noexcept : CComPtr<T>(o.p) {}
	template <class U>
	CComQIPtr(U* lp) noexcept { query(lp); }
	CComQIPtr& operator=(T* lp) noexcept { CComPtr<T>::operator=(lp); return *this; }
	CComQIPtr& operator=(const CComQIPtr& o) noexcept { CComPtr<T>::operator=(o.p); return *this; }
	CComQIPtr& operator=(std::nullptr_t) noexcept { this->Release(); return *this; }
	template <class U>
	CComQIPtr& operator=(U* lp) noexcept { query(lp); return *this; }

private:
	// §REVIEW-1215 R034：先查詢到暫存指標並檢查 HRESULT，成功才替換舊參考，避免同物件先 Release 再 QueryInterface 的 use-after-free
	template <class U>
	void query(U* lp) noexcept {
		T* tmp = nullptr;
		HRESULT hr = lp ? lp->QueryInterface(__uuidof(T), reinterpret_cast<void**>(&tmp)) : E_POINTER;
		if (SUCCEEDED(hr)) {
			if (this->p) this->p->Release();
			this->p = tmp;
		}
	}
};
#endif
