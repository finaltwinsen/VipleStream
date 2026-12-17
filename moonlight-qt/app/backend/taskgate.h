#pragma once

// §CM-TASK-GATE（2026-12-17）：背景工作要碰「可能比它先被刪掉的擁有者」時過的門。
//
// ComputerManager 把加入電腦、配對、結束遊戲、刪除主機丟到執行緒池。那些工作握著 manager 與主機物件的裸指標，中間夾著
// 連網路（STUN 幾秒、配對等 PIN 沒有上限）。manager 先被刪掉時它們還在跑：命令列的 list／pair 一有結果就刪 manager；
// 一般結束時 mDNS 用的執行緒池沒有人等。工作連完網路回來，碰到的就是已經釋放的記憶體。
//
// 規則：
//   - 工作握著這個物件的 shared_ptr（它活得比擁有者久）。只有 Scope 成立的範圍裡才可以解參考擁有者與它管的物件；
//   - Scope 裡只做短的事（拿鎖、搬欄位、起執行緒）。連網路、睡覺一律在外面做，回來再進一次門；
//   - 擁有者解構的第一步呼叫 close()：之後誰都進不來，並等已經在裡面的離開。
// close() 因此不需要逾時：它等的不是工作做完，只是門裡的那幾行；工作之後進不了門，自己就收工。
//
// 只用標準函式庫，tests/cli_exit/task_gate_test.cpp 直接 include。

#include <condition_variable>
#include <memory>
#include <mutex>

class TaskGate
{
public:
    class Scope
    {
    public:
        explicit Scope(const std::shared_ptr<TaskGate>& gate) : m_Gate(gate->enter() ? gate.get() : nullptr) {}
        ~Scope() { leave(); }
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

        // false＝門關了（擁有者正在解構或已經不在）：不可以再碰它，收工
        explicit operator bool() const { return m_Gate != nullptr; }

        // 提早離開（接下來要連網路）。之後這個 Scope 不成立；要再碰擁有者就另外開一個
        void leave()
        {
            if (m_Gate != nullptr) {
                m_Gate->leave();
                m_Gate = nullptr;
            }
        }

    private:
        TaskGate* m_Gate;  // 呼叫端手上的 shared_ptr 活得比 Scope 久
    };

    // 擁有者解構時呼叫，而且要在開始拆任何東西之前。不可以在 Scope 裡呼叫（會等自己）
    void close()
    {
        std::unique_lock<std::mutex> lock(m_Mutex);
        m_Closed = true;
        m_Empty.wait(lock, [this] { return m_Inside == 0; });
    }

    // 只用來提早放棄還沒開始的工作；回 false 不代表接下來可以碰擁有者，那要開 Scope
    bool closed() const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_Closed;
    }

private:
    bool enter()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_Closed) {
            return false;
        }
        m_Inside++;
        return true;
    }

    void leave()
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (--m_Inside == 0) {
            m_Empty.notify_all();
        }
    }

    mutable std::mutex m_Mutex;
    std::condition_variable m_Empty;
    int m_Inside = 0;
    bool m_Closed = false;
};
