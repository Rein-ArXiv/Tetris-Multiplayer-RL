// WSS boundary for native and future browser clients. Boost.Beast owns RFC 6455
// parsing and OpenSSL owns TLS; Tetris's byte protocol is forwarded unchanged.
// One asynchronous read/write in each direction bounds buffering and applies
// backpressure. All handlers run on one io_context thread.
#include <boost/asio.hpp>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/beast/ssl.hpp>
#include <boost/beast/websocket.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <openssl/ssl.h>
#include <array>
#include <charconv>
#include <chrono>
#include <csignal>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>

namespace asio=boost::asio;
namespace beast=boost::beast;
namespace http=beast::http;
namespace websocket=beast::websocket;
using tcp=asio::ip::tcp;
using Error=boost::system::error_code;
using Clock=std::chrono::steady_clock;

#include "../core/ip_bucket.h"

struct Limits {
    bool trustProxy=false;
    bool forwardIp=false;
    size_t total=0;
    std::unordered_map<std::string,size_t> perIp;
    std::set<std::string> origins;
    unsigned short backendPort=7777;
};
struct SlotLease {
    Limits& limits;
    std::string key;
    SlotLease(Limits& l, const std::string& ip, bool deferIp = false)
        : limits(l), key(deferIp ? std::string{} : core::ip_bucket_from_text(ip)) {
        if(!key.empty()) ++limits.perIp[key];
        ++limits.total;
    }
    SlotLease(const SlotLease&) = delete;
    void release() {
        if(key.empty()) return;
        auto it=limits.perIp.find(key);
        if(it!=limits.perIp.end() && --it->second==0) limits.perIp.erase(it);
        key.clear();
    }
    bool transfer(const std::string& ip) {
        auto next=core::ip_bucket_from_text(ip);
        if(next.empty())return false;
        if(!key.empty() && next==key)return true;
        auto& count=limits.perIp[next];
        if(count>=16)return false;
        ++count;
        release();
        key.swap(next);
        return true;
    }
    ~SlotLease(){release();--limits.total;}
};

class Connection : public std::enable_shared_from_this<Connection> {
    websocket::stream<beast::ssl_stream<beast::tcp_stream>, false> ws_;
    tcp::socket backend_;
    asio::steady_timer deadline_;
    beast::flat_buffer handshakeBuffer_, clientBuffer_;
    http::request_parser<http::empty_body> request_;
    std::array<unsigned char,16*1024> backendBuffer_{};
    Limits& limits_;
    SlotLease lease_;
    std::string ip_, preface_;
    unsigned short port_;
    bool closed_=false;
    Clock::time_point budgetAt_=Clock::now();
    double tokens_=128*1024;

    bool failed(Error error) {if(error){close();return true;}return false;}
    bool charge(size_t size) {
        auto now=Clock::now();
        tokens_=std::min(128.0*1024,tokens_+std::chrono::duration<double>(now-budgetAt_).count()*64*1024);
        budgetAt_=now;
        if(tokens_<size)return false;
        tokens_-=size;return true;
    }
    void from_client() {
        ws_.async_read(clientBuffer_,[self=shared_from_this()](Error error,size_t size) {
            if(self->failed(error))return;
            if(!self->ws_.got_binary() || !self->charge(size)){self->close();return;}
            asio::async_write(self->backend_,self->clientBuffer_.data(),
                [self](Error error,size_t) {
                    if(self->failed(error))return;
                    self->clientBuffer_.consume(self->clientBuffer_.size());
                    self->from_client();
                });
        });
    }
    void from_backend() {
        backend_.async_read_some(asio::buffer(backendBuffer_),[self=shared_from_this()](Error error,size_t size) {
            if(error==asio::error::eof && !self->closed_) {
                // The previous WebSocket write completed before this read.
                self->deadline_.expires_after(std::chrono::seconds(1));
                self->deadline_.async_wait([self](Error ec){if(!ec)self->close();});
                self->ws_.async_close(websocket::close_code::normal,[self](Error){self->close();});
                return;
            }
            if(self->failed(error))return;
            self->ws_.async_write(asio::buffer(self->backendBuffer_.data(),size),
                [self](Error error,size_t) {if(!self->failed(error))self->from_backend();});
        });
    }
    void upgrade() {
        http::async_read(ws_.next_layer(),handshakeBuffer_,request_,
            [self=shared_from_this()](Error error,size_t) {
                if(self->failed(error))return;
                const auto& req=self->request_.get();
                if(self->limits_.trustProxy && core::is_loopback(self->ip_)) {
                    std::string forwarded;
                    size_t xffCount=0;
                    for(const auto& field:req) {
                        if(beast::iequals(field.name_string(),"X-Forwarded-For")) {
                            ++xffCount;
                            forwarded=core::forwarded_address(std::string(field.value()));
                        }
                    }
                    if(xffCount!=1 || !self->lease_.transfer(forwarded)){self->close();return;}
                    self->ip_=std::move(forwarded);
                }
                const std::string origin(req[http::field::origin]);
                // Native clients send no Origin and authenticate with the same
                // single-use ticket. Browser origins must be explicitly listed.
                if(req.target()!="/play" || !websocket::is_upgrade(req) ||
                   req.count(http::field::origin)>1 ||
                   (req.count(http::field::origin)>0 && !self->limits_.origins.count(origin)) ||
                   self->handshakeBuffer_.size()!=0) {self->close();return;}
                self->ws_.set_option(websocket::stream_base::timeout{
                    std::chrono::seconds(5),std::chrono::seconds(30),true});
                self->ws_.read_message_max(16*1024);
                self->ws_.binary(true);
                self->ws_.async_accept(req,[self](Error error) {
                    if(self->failed(error))return;
                    self->backend_.async_connect({asio::ip::address_v4::loopback(),self->limits_.backendPort},
                        [self](Error error) {
                            if(self->failed(error))return;
                            self->backend_.set_option(tcp::no_delay(true),error);
                            if(self->failed(error))return;
                            auto start=[self](Error ec,size_t) {
                                if(self->failed(ec))return;
                                self->deadline_.cancel();self->from_client();self->from_backend();
                            };
                            if(!self->limits_.forwardIp){start({},0);return;}
                            const bool v6=self->ip_.find(':')!=std::string::npos;
                            self->preface_=std::string(v6?"PROXY TCP6 ":"PROXY TCP4 ")+self->ip_+
                                (v6?" ::1 ":" 127.0.0.1 ")+std::to_string(self->port_)+" "+
                                std::to_string(self->limits_.backendPort)+"\r\n";
                            asio::async_write(self->backend_,asio::buffer(self->preface_),start);
                        });
                });
            });
    }
public:
    Connection(tcp::socket socket,asio::ssl::context& tls,Limits& limits,std::string ip,unsigned short port)
        :ws_(std::move(socket),tls),backend_(ws_.get_executor()),deadline_(ws_.get_executor()),
         limits_(limits),lease_(limits,ip,limits.trustProxy && core::is_loopback(ip)),ip_(std::move(ip)),port_(port) {
        request_.header_limit(8192);request_.body_limit(0);
    }
    void run() {
        Error error;
        beast::get_lowest_layer(ws_).socket().set_option(tcp::no_delay(true),error);
        if(failed(error))return;
        deadline_.expires_after(std::chrono::seconds(5));
        deadline_.async_wait([self=shared_from_this()](Error error){if(!error)self->close();});
        ws_.next_layer().async_handshake(asio::ssl::stream_base::server,
            [self=shared_from_this()](Error error){if(!self->failed(error))self->upgrade();});
    }
    void close() {
        if(closed_)return;
        closed_=true;
        deadline_.cancel();Error ignored;
        backend_.cancel(ignored);backend_.close(ignored);
        auto& socket=beast::get_lowest_layer(ws_).socket();
        socket.cancel(ignored);socket.close(ignored);
    }
};

unsigned short port_number(const std::string& text) {
    unsigned value=0;auto r=std::from_chars(text.data(),text.data()+text.size(),value);
    if(r.ec!=std::errc{} || r.ptr!=text.data()+text.size() || value==0 || value>65535)
        throw std::runtime_error("port must be 1..65535");
    return static_cast<unsigned short>(value);
}
int main(int argc,char** argv) {
    try {
        std::string cert,key,bind="0.0.0.0";
        unsigned short port=8443;
        Limits limits;
        for(int i=1;i<argc;++i) {
            std::string arg=argv[i];
            if(arg=="--help") {
                std::cout<<"tetris_wss_gateway --cert chain.pem --key key.pem [--port 8443] [--bind 0.0.0.0]\n"
                         <<"  [--backend-port 7777] [--forward-client-ip] [--trust-loopback-proxy] [--origin https://game.example.com] (repeatable)\n"
                         <<"Backend is always 127.0.0.1. Start relay with --loopback-only.\n";return 0;
            }
            if(arg=="--trust-loopback-proxy"){limits.trustProxy=true;continue;}
            if(arg=="--forward-client-ip"){limits.forwardIp=true;continue;}
            if(i+1==argc)throw std::runtime_error("missing option value");
            std::string value=argv[++i];
            if(arg=="--cert")cert=value;
            else if(arg=="--key")key=value;
            else if(arg=="--port")port=port_number(value);
            else if(arg=="--backend-port")limits.backendPort=port_number(value);
            else if(arg=="--bind")bind=value;
            else if(arg=="--origin") {
                if(value.rfind("https://",0)!=0 || value.find_first_of("*\r\n\t ,")!=std::string::npos)
                    throw std::runtime_error("origin must be an exact HTTPS origin");
                limits.origins.insert(value);
            } else throw std::runtime_error("unknown option");
        }
        if(cert.empty() || key.empty())throw std::runtime_error("TLS certificate and private key are required");
        if(limits.trustProxy && !core::is_loopback(bind))
            throw std::runtime_error("--trust-loopback-proxy requires a loopback --bind address");
        asio::ssl::context tls(asio::ssl::context::tls_server);
        asio::io_context io;
        SSL_CTX_set_min_proto_version(tls.native_handle(),TLS1_2_VERSION);
        tls.use_certificate_chain_file(cert);tls.use_private_key_file(key,asio::ssl::context::pem);
        if(SSL_CTX_check_private_key(tls.native_handle())!=1)throw std::runtime_error("certificate/key mismatch");
        tcp::acceptor acceptor(io,{asio::ip::make_address(bind),port});
        std::vector<std::weak_ptr<Connection>> sessions;
        std::function<void()> accept;
        accept=[&] {
            acceptor.async_accept([&](Error error,tcp::socket socket) {
                if(!acceptor.is_open())return;
                if(!error) {
                    auto endpoint=socket.remote_endpoint(error);
                    if(error){accept();return;}
                    try {
                        auto ip=core::ip_bucket_from_text(endpoint.address().to_string(),128);
                        auto key=core::ip_bucket_from_text(ip);
                        auto found=limits.perIp.find(key);
                        if(!key.empty() && limits.total<128 && ((limits.trustProxy && core::is_loopback(ip)) || found==limits.perIp.end() || found->second<16)) {
                            auto session=std::make_shared<Connection>(std::move(socket),tls,limits,ip,endpoint.port());
                            sessions.erase(std::remove_if(sessions.begin(),sessions.end(),[](const auto& w){return w.expired();}),sessions.end());
                            sessions.push_back(session);session->run();
                        }
                    } catch(const std::exception& e) {
                        std::cerr<<"[wss] connection setup failed: "<<e.what()<<"\n";
                    }
                }
                accept();
            });
        };
        asio::signal_set signals(io,SIGINT,SIGTERM);
        signals.async_wait([&](Error,int){
            Error ignored;acceptor.close(ignored);
            for(auto& weak:sessions)if(auto session=weak.lock())session->close();
        });
        accept();std::cout<<"[wss] TLS gateway listening on "<<bind<<":"<<port<<"\n"<<std::flush;
        io.run();
    } catch(const std::exception& error) {std::cerr<<"[wss] "<<error.what()<<"\n";return 1;}
}
