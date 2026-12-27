#pragma once

namespace openstation {

namespace tool_scope_detail {
// Thread-local marker shared by AssistantManager and external tool workers.
// Thread-local state only — not a lock.
inline thread_local bool in_session_tool_call = false;
} // namespace tool_scope_detail

// Nesting-safe scope: restores the previous flag value on destruction so nested
// tool invocations on the same worker thread never clear an outer scope.
struct SessionToolCallScope {
    bool prev_;
    SessionToolCallScope()
        : prev_(tool_scope_detail::in_session_tool_call) {
        tool_scope_detail::in_session_tool_call = true;
    }
    ~SessionToolCallScope() { tool_scope_detail::in_session_tool_call = prev_; }
    SessionToolCallScope(const SessionToolCallScope&) = delete;
    SessionToolCallScope& operator=(const SessionToolCallScope&) = delete;
};

} // namespace openstation
