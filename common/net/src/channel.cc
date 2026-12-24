#include "te/net/channel.h"

#include "te/net/base/logging.h"
#include "te/net/event_loop.h"

#include <poll.h>
#include <string>

namespace te::net {

namespace {

class EventHandlingGuard {
 public:
  explicit EventHandlingGuard(bool* flag) noexcept : flag_(flag) {
    *flag_ = true;
  }
  ~EventHandlingGuard() { *flag_ = false; }

  EventHandlingGuard(const EventHandlingGuard&) = delete;
  EventHandlingGuard& operator=(const EventHandlingGuard&) = delete;

 private:
  bool* flag_;
};

std::string EventsToStringImpl(int fd, int ev) {
  std::string out = std::to_string(fd) + ": ";
  if ((ev & POLLIN) != 0) {
    out += "IN ";
  }
  if ((ev & POLLPRI) != 0) {
    out += "PRI ";
  }
  if ((ev & POLLOUT) != 0) {
    out += "OUT ";
  }
  if ((ev & POLLHUP) != 0) {
    out += "HUP ";
  }
#ifdef POLLRDHUP
  if ((ev & POLLRDHUP) != 0) {
    out += "RDHUP ";
  }
#endif
  if ((ev & POLLERR) != 0) {
    out += "ERR ";
  }
  if ((ev & POLLNVAL) != 0) {
    out += "NVAL ";
  }
  return out;
}

}  // namespace

const int Channel::kNoneEvent = 0;
const int Channel::kReadEvent = POLLIN | POLLPRI;
const int Channel::kWriteEvent = POLLOUT;

Channel::Channel(EventLoop* loop, int fd)
    : loop_(loop),
      fd_(fd),
      events_(0),
      revents_(0),
      index_(-1),
      log_hup_(true),
      tied_(false),
      event_handling_(false),
      added_to_loop_(false) {}

Channel::~Channel() {
  if (event_handling_) {
    LOG_ERROR << "Channel::~Channel() fd=" << fd_
              << " destroyed while event_handling_ is true";
  }
  if (added_to_loop_) {
    LOG_WARN << "Channel::~Channel() fd=" << fd_
             << " destroyed while added_to_loop_ is true";
  }
}

void Channel::Tie(const std::shared_ptr<void>& obj) {
  tie_ = obj;
  tied_ = true;
}

void Channel::Update() {
  if (loop_ != nullptr) {
    added_to_loop_ = true;
    loop_->UpdateChannel(this);
  } else if (update_handler_) {
    added_to_loop_ = true;
    update_handler_(this);
  }
}

void Channel::Remove() {
  if (!IsNoneEvent()) {
    LOG_WARN << "Channel::Remove() fd=" << fd_
             << " called while events=" << EventsToString();
  }
  added_to_loop_ = false;
  if (loop_ != nullptr) {
    loop_->RemoveChannel(this);
  } else if (remove_handler_) {
    remove_handler_(this);
  }
}

void Channel::HandleEvent(Timestamp receive_time) {
  if (tied_) {
    std::shared_ptr<void> guard = tie_.lock();
    if (guard) {
      HandleEventWithGuard(receive_time);
    }
  } else {
    HandleEventWithGuard(receive_time);
  }
}

void Channel::HandleEventWithGuard(Timestamp receive_time) {
  EventHandlingGuard guard(&event_handling_);
  LOG_TRACE << ReventsToString();

  if ((revents_ & POLLHUP) != 0 && (revents_ & POLLIN) == 0) {
    if (log_hup_) {
      LOG_WARN << "fd = " << fd_ << " Channel::HandleEvent() POLLHUP";
    }
    if (close_callback_) {
      close_callback_();
    }
  }

  if ((revents_ & POLLNVAL) != 0) {
    LOG_WARN << "fd = " << fd_ << " Channel::HandleEvent() POLLNVAL";
  }

  if ((revents_ & (POLLERR | POLLNVAL)) != 0) {
    if (error_callback_) {
      error_callback_();
    }
  }

#ifdef POLLRDHUP
  constexpr int kReadMask = POLLIN | POLLPRI | POLLRDHUP;
#else
  constexpr int kReadMask = POLLIN | POLLPRI;
#endif
  if ((revents_ & kReadMask) != 0) {
    if (read_callback_) {
      read_callback_(receive_time);
    }
  }

  if ((revents_ & POLLOUT) != 0) {
    if (write_callback_) {
      write_callback_();
    }
  }
}

std::string Channel::EventsToString() const {
  return EventsToStringImpl(fd_, events_);
}

std::string Channel::ReventsToString() const {
  return EventsToStringImpl(fd_, revents_);
}

}  // namespace te::net
