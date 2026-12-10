#include "transport/sip.hpp"

#include <sofia-sip/hostdomain.h>
#include <sofia-sip/nta_tag.h>
#include <sofia-sip/nua.h>
#include <sofia-sip/sip_status.h>
#include <sofia-sip/sip_tag.h>
#include <sofia-sip/su.h>
#include <sofia-sip/su_alloc.h>
#include <sofia-sip/su_string.h>
#include <sofia-sip/su_wait.h>
#include <sofia-sip/url.h>

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <future>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <thread>
#include <unordered_map>

namespace meili::transport {
namespace {
using namespace std::chrono_literals;

struct SofiaLibrary {
    SofiaLibrary() {
        if (su_init() != 0) throw std::runtime_error("cannot initialize Sofia-SIP");
    }
    ~SofiaLibrary() { su_deinit(); }
};

void check_sdp(const std::string& value) {
    if (value.empty() || value.size() > 16384 || value.find('\0') != value.npos)
        throw std::invalid_argument("SIP requires an SDP body of 1..16384 bytes");
}

void check_destination(const std::string& value) {
    if (value.empty() || value.size() > 2048 ||
        std::any_of(value.begin(), value.end(), [](unsigned char c) { return c <= 32 || c >= 127; }))
        throw std::invalid_argument("invalid SIP destination");
    su_home_t home = SU_HOME_INIT(home);
    auto* url = url_make(&home, value.c_str());
    // The peer address is a URI, never an extra set of request headers.
    const bool valid = url && url->url_type == url_sip && url->url_host && *url->url_host &&
        !url->url_headers && (!url->url_params || su_casematch(url->url_params, "transport=udp"));
    su_home_deinit(&home);
    if (!valid) throw std::invalid_argument("expected a direct sip: UDP URI");
}

std::string read_sdp(const sip_t* sip) {
    if (!sip || !sip->sip_content_type || !sip->sip_content_type->c_type ||
        !su_casematch(sip->sip_content_type->c_type, "application/sdp") || !sip->sip_payload)
        return {};
    const auto* body = sip->sip_payload;
    if (!body->pl_data || body->pl_len == 0 || body->pl_len > 16384) return {};
    std::string sdp(body->pl_data, body->pl_len);
    return sdp.find('\0') == sdp.npos ? sdp : std::string{};
}
} // namespace

struct SipEndpoint::Impl {
    enum class State { dialing, ringing, answering, active, ending };
    struct Dialog {
        SipCallId id;
        State state;
        int final_status = 200;
        std::string answer;
    };

    su_root_t* root = nullptr;
    nua_t* nua = nullptr;
    std::thread reactor;
    std::string address;
    bool have_contact = false;
    bool stopping = false;
    std::unordered_map<nua_handle_t*, Dialog> calls;
    SipCallId sequence = 0;
    std::mutex event_mutex;
    std::condition_variable arrived;
    std::deque<SipEvent> events;

    Impl(const std::string& ip, std::uint16_t port) {
        if (ip.find('\0') != ip.npos || !host_is_ip4_address(ip.c_str()) || ip == "0.0.0.0")
            throw std::invalid_argument("SIP bind requires a concrete IPv4 address");
        static const SofiaLibrary library;
        const auto bind_uri = "sip:" + ip + ":" + (port ? std::to_string(port) : "*") + ";transport=udp";
        std::promise<void> ready;
        auto started = ready.get_future();
        reactor = std::thread([this, &ready, bind_uri, ip] {
            root = su_root_create(nullptr);
            if (root) {
                nua = nua_create(root, callback, this, NUTAG_URL(bind_uri.c_str()),
                                 SIPTAG_FROM_STR(("sip:meili@" + ip).c_str()),
                                 NUTAG_MEDIA_ENABLE(0), NUTAG_AUTOACK(1), NUTAG_AUTOANSWER(0),
                                 NUTAG_AUTOALERT(0), TAG_END());
            }
            if (nua) {
                nua_get_params(nua, TAG_ANY(), TAG_END());
                const auto limit = std::chrono::steady_clock::now() + 5s;
                while (!have_contact && std::chrono::steady_clock::now() < limit)
                    su_root_step(root, 100);
            }
            if (address.empty()) {
                ready.set_exception(std::make_exception_ptr(std::runtime_error("SIP bind failed")));
                if (nua) nua_shutdown(nua);
            } else {
                ready.set_value();
            }
            if (nua) {
                su_root_run(root);
                nua_destroy(nua);
            }
            if (root) su_root_destroy(root);
        });
        try { started.get(); }
        catch (...) { reactor.join(); throw; }
    }

    ~Impl() {
        execute([this] {
            stopping = true;
            for (auto& [handle, dialog] : calls) nua_handle_destroy(handle);
            calls.clear();
            nua_shutdown(nua);
        });
        reactor.join();
    }

    template<class F> void execute(F action) {
        std::packaged_task<void()> task(std::move(action));
        auto result = task.get_future();
        auto invoke = [](void* arg) -> int {
            (*static_cast<std::packaged_task<void()>*>(arg))();
            return 0;
        };
        if (su_task_execute(su_root_task(root), invoke, &task, nullptr) < 0)
            throw std::runtime_error("SIP reactor dispatch failed");
        result.get();
    }

    void emit(SipEvent event) {
        {
            std::lock_guard lock(event_mutex);
            events.push_back(std::move(event));
        }
        arrived.notify_one();
    }

    bool has_capacity() {
        std::lock_guard lock(event_mutex);
        return calls.size() < 32 && events.size() < 128;
    }

    auto find_call(SipCallId id) {
        auto found = std::find_if(calls.begin(), calls.end(),
                                  [id](const auto& item) { return item.second.id == id; });
        if (found == calls.end()) throw std::logic_error("unknown SIP call");
        return found;
    }

    static void callback(nua_event_t ev, int status, const char*, nua_t*, nua_magic_t* magic,
                         nua_handle_t* h, nua_hmagic_t*, const sip_t* sip, tagi_t tags[]) {
        static_cast<Impl*>(magic)->on_event(ev, status, h, sip, tags);
    }

    void on_event(nua_event_t ev, int status, nua_handle_t* handle, const sip_t* sip, tagi_t* tags) {
        if (ev == nua_r_shutdown && status >= 200) {
            su_root_break(root);
            return;
        }
        if (stopping) return;
        if (ev == nua_r_get_params) {
            const sip_contact_t* contact = nullptr;
            tl_gets(tags, NTATAG_CONTACT_REF(contact), TAG_END());
            if (contact && contact->m_url->url_host) {
                const auto* url = contact->m_url;
                address = "sip:meili@" + std::string(url->url_host) + ":" +
                          (url->url_port ? url->url_port : "5060") + ";transport=udp";
            }
            have_contact = true;
            return;
        }
        auto it = calls.find(handle);
        if (ev == nua_i_invite && status < 200) {
            if (it != calls.end()) {
                nua_respond(handle, 488, sip_status_phrase(488), TAG_END());
                return;
            }
            auto offer = read_sdp(sip);
            if (offer.empty() || !has_capacity()) {
                const int code = offer.empty() ? 488 : 503;
                nua_respond(handle, code, sip_status_phrase(code), TAG_END());
                nua_handle_destroy(handle);
                return;
            }
            auto id = ++sequence;
            calls.emplace(handle, Dialog{id, State::ringing, 200, {}});
            nua_respond(handle, 180, "Ringing", TAG_END());
            emit({SipEventType::incoming, id, 180, std::move(offer)});
            return;
        }
        if (it == calls.end()) {
            if (handle && nua_event_is_incoming_request(ev)) nua_handle_destroy(handle);
            return;
        }
        auto& dialog = it->second;
        const bool challenged = ev == nua_r_invite && (status == 401 || status == 407);
        if (challenged || ev == nua_i_terminated) {
            // A Digest challenge can leave Sofia waiting for credentials without
            // a terminated event. This direct-dial endpoint has no credentials.
            const int code = challenged || (dialog.final_status == 200 && status >= 300)
                           ? status : dialog.final_status;
            const auto id = dialog.id;
            calls.erase(it);
            nua_handle_destroy(handle);
            emit({SipEventType::ended, id, code, {}});
            return;
        }
        if (ev == nua_r_invite && status >= 200 && status < 300) {
            dialog.answer = read_sdp(sip);
            if (dialog.answer.empty()) {
                dialog.final_status = 488;
                dialog.state = State::ending;
            }
        } else if (ev == nua_r_invite && status >= 300) {
            dialog.final_status = status;
        } else if (ev == nua_i_cancel) {
            dialog.final_status = 487;
            dialog.state = State::ending;
        } else if (ev == nua_i_active) {
            // A final 2xx may cross our CANCEL. Finish the confirmed dialog with BYE.
            if (dialog.state == State::ending) nua_bye(handle, TAG_END());
            else if (dialog.state != State::active) {
                dialog.state = State::active;
                emit({SipEventType::established, dialog.id, 200, std::move(dialog.answer)});
            }
        }
    }
};

SipEndpoint::SipEndpoint(const std::string& bind_ipv4, std::uint16_t port)
    : impl_(std::make_unique<Impl>(bind_ipv4, port)) {}
SipEndpoint::~SipEndpoint() = default;
std::string SipEndpoint::uri() const { return impl_->address; }

SipCallId SipEndpoint::invite(const std::string& destination, const std::string& sdp_offer) {
    check_destination(destination);
    check_sdp(sdp_offer);
    SipCallId id{};
    impl_->execute([&] {
        if (!impl_->has_capacity()) throw std::runtime_error("SIP endpoint is busy");
        auto* handle = nua_handle(impl_->nua, nullptr, SIPTAG_TO_STR(destination.c_str()), TAG_END());
        if (!handle) throw std::runtime_error("cannot allocate SIP dialog");
        id = ++impl_->sequence;
        impl_->calls.emplace(handle, Impl::Dialog{id, Impl::State::dialing, 200, {}});
        nua_invite(handle, NUTAG_URL(destination.c_str()), SIPTAG_CONTENT_TYPE_STR("application/sdp"),
                   SIPTAG_PAYLOAD_STR(sdp_offer.c_str()), TAG_END());
    });
    return id;
}

void SipEndpoint::answer(SipCallId id, const std::string& sdp_answer) {
    check_sdp(sdp_answer);
    impl_->execute([&] {
        auto it = impl_->find_call(id);
        if (it->second.state != Impl::State::ringing) throw std::logic_error("call is not ringing");
        it->second.state = Impl::State::answering;
        nua_respond(it->first, 200, "OK", SIPTAG_CONTENT_TYPE_STR("application/sdp"),
                    SIPTAG_PAYLOAD_STR(sdp_answer.c_str()), TAG_END());
    });
}

void SipEndpoint::reject(SipCallId id, int status) {
    if (status < 400 || status > 699) throw std::invalid_argument("expected a SIP failure status");
    impl_->execute([&] {
        auto it = impl_->find_call(id);
        if (it->second.state != Impl::State::ringing) throw std::logic_error("call is not ringing");
        it->second.state = Impl::State::ending;
        it->second.final_status = status;
        nua_respond(it->first, status, sip_status_phrase(status), TAG_END());
    });
}

void SipEndpoint::hangup(SipCallId id) {
    impl_->execute([&] {
        auto it = impl_->find_call(id);
        if (it->second.state == Impl::State::dialing) nua_cancel(it->first, TAG_END());
        else if (it->second.state == Impl::State::active) nua_bye(it->first, TAG_END());
        else throw std::logic_error("hangup requires an outgoing or established call");
        it->second.state = Impl::State::ending;
    });
}

std::optional<SipEvent> SipEndpoint::wait_event(std::chrono::milliseconds timeout) {
    std::unique_lock lock(impl_->event_mutex);
    if (!impl_->arrived.wait_for(lock, timeout, [this] { return !impl_->events.empty(); }))
        return {};
    auto event = std::move(impl_->events.front());
    impl_->events.pop_front();
    return event;
}
} // namespace meili::transport
