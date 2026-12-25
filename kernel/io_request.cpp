// Common asynchronous I/O request state machine (include/kernel/io_request.hpp).

#include "kernel/io_request.hpp"

namespace io {

bool Request::reset() {
    if (active()) {
        return false;
    }
    id = 0;
    deadline_ns = 0;
    state = State::idle;
    status = Status::ok;
    bytes_transferred = 0;
    callback_held = false;
    return true;
}

void Queue::initialize(const DeviceHooks& hooks) {
    hooks_ = hooks;
    for (Request*& slot : slots_) {
        slot = nullptr;
    }
    count_ = 0;
    next_id_ = 1;
    completed_count_ = 0;
    late_completion_count_ = 0;
    draining_ = false;
}

bool Queue::find_slot(const Request* request, size_t& index) const {
    if (request == nullptr) {
        return false;
    }
    for (size_t i = 0; i < count_; ++i) {
        if (slots_[i] == request) {
            index = i;
            return true;
        }
    }
    return false;
}

void Queue::drop_device_references(const Request& request) const {
    if (hooks_.drop == nullptr) {
        return;
    }
    if (request.callback_held) {
        (void)hooks_.drop(hooks_.context, lifecycle::Holder::callback);
    }
    (void)hooks_.drop(hooks_.context, lifecycle::Holder::request);
}

bool Queue::submit(Request& request, uint64_t deadline_ns) {
    if (draining_ || count_ >= kMaxInFlight || request.active()) {
        return false;
    }

    const bool has_callback = request.on_complete != nullptr;
    if (hooks_.take != nullptr) {
        if (!hooks_.take(hooks_.context, lifecycle::Holder::request)) {
            return false;
        }
        if (has_callback && !hooks_.take(hooks_.context, lifecycle::Holder::callback)) {
            if (hooks_.drop != nullptr) {
                (void)hooks_.drop(hooks_.context, lifecycle::Holder::request);
            }
            return false;
        }
    }

    request.id = next_id_++;
    request.deadline_ns = deadline_ns;
    request.state = State::submitted;
    request.status = Status::ok;
    request.bytes_transferred = 0;
    request.callback_held = has_callback;
    slots_[count_++] = &request;
    return true;
}

bool Queue::complete(Request& request, Status status, size_t bytes_transferred) {
    size_t index = 0;
    if (request.state != State::submitted || !find_slot(&request, index)) {
        if (request.state == State::completed || request.state == State::completing) {
            ++late_completion_count_;
        }
        return false;
    }

    // Claim the terminal transition and remove from the active table before
    // invoking the callback so re-entrant cancel/complete/expire calls cannot
    // observe this request as still submitted.
    request.state = State::completing;
    request.status = status;
    request.bytes_transferred = bytes_transferred;
    slots_[index] = slots_[--count_];
    slots_[count_] = nullptr;

    if (request.on_complete != nullptr) {
        request.on_complete(request, status, bytes_transferred);
    }

    drop_device_references(request);
    request.callback_held = false;
    request.state = State::completed;
    ++completed_count_;
    return true;
}

bool Queue::cancel(Request& request) {
    return complete(request, Status::cancelled, 0);
}

size_t Queue::expire_timeouts(uint64_t now_ns, size_t budget) {
    size_t expired = 0;
    size_t index = 0;
    while (index < count_ && expired < budget) {
        Request* req = slots_[index];
        if (req != nullptr && req->deadline_ns != 0 && now_ns >= req->deadline_ns) {
            if (complete(*req, Status::timed_out, 0)) {
                ++expired;
                // slots_[index] was replaced with the last element; re-check index.
                continue;
            }
        }
        ++index;
    }
    return expired;
}

void Queue::begin_draining() {
    draining_ = true;
}

void Queue::end_draining() {
    draining_ = false;
}

size_t Queue::fail_all(Status status) {
    size_t failed = 0;
    while (count_ != 0) {
        Request* req = slots_[count_ - 1];
        if (req == nullptr) {
            --count_;
            continue;
        }
        if (complete(*req, status, 0)) {
            ++failed;
        } else {
            --count_;
        }
    }
    return failed;
}

const char* status_name(Status status) {
    switch (status) {
    case Status::ok: return "ok";
    case Status::io_error: return "io_error";
    case Status::timed_out: return "timed_out";
    case Status::cancelled: return "cancelled";
    case Status::device_removed: return "device_removed";
    case Status::invalid: return "invalid";
    case Status::busy: return "busy";
    }
    return "?";
}

} // namespace io
