#pragma once
#include "demo.hpp"
#include <mutex>

namespace demo {
class ManagedShares {
    struct Share {
        std::string id, url, owner, description, expires;
        bool downloadable = false;
        unsigned revision = 1;

        std::string publicJson() const {
            return "{\"id\":"+jsonString(id)+",\"url\":"+jsonString(url)+"}";
        }
        std::string nativeJson() const {
            return "{\"id\":"+jsonString(id)+",\"username\":"+jsonString(owner)+",\"contents\":\"Fixture song\","+
                "\"description\":"+jsonString(description)+",\"expiresAt\":"+jsonString(expires)+
                ",\"downloadable\":"+(downloadable?"true":"false")+",\"updatedAt\":"+jsonString(std::to_string(revision))+"}";
        }
    };
    std::map<std::string,Share> shares_;
    std::mutex mutex_;
public:
    std::string create(const std::string& origin,const std::string& user) {
        const auto key=tangerine::randomHex();
        std::lock_guard lock(mutex_);
        auto& s=shares_[key];
        s.id=key;
        s.url=origin+"/share/"+key;
        s.owner=user;
        return s.publicJson();
    }
    std::string list(bool native,int start,int end) {
        std::lock_guard lock(mutex_);
        std::string result="[";
        int index=0;
        for (const auto& [id,s]:shares_) {
            if (index>=start && index<end) {
                if (result.size()>1) result+=',';
                result+=native ? s.nativeJson() : s.publicJson();
            }
            ++index;
        }
        return result+"]";
    }
    std::string access(const std::string& id,const std::string& method,const std::string& body) {
        std::lock_guard lock(mutex_);
        auto found=shares_.find(id);
        if (found==shares_.end()) return {};
        if (method=="DELETE") {shares_.erase(found);return "{}";}
        auto& s=found->second;
        if (method=="PUT") {
            simdjson::dom::parser parser;
            auto data=parser.parse(body).value();
            const auto downloadable=data["downloadable"].get_bool().value();
            s.description=field(data,"description");
            s.downloadable=downloadable;
            if (auto expiry=field(data,"expiresAt");!expiry.empty()) s.expires=expiry;
            ++s.revision;
        }
        return s.nativeJson();
    }
};
}
