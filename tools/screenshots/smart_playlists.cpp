#include "smart_playlists.hpp"
#include <algorithm>

namespace demo {
namespace {
// Model the rules exercised by the fixture. Unsupported operators fail explicitly.
bool matchesRule(Element song, Element group) {
    simdjson::dom::array conditions;
    const bool all = !group["all"].get_array().get(conditions);
    if (!all && group["any"].get_array().get(conditions)) throw Error("Expected an all or any group.");
    for (auto condition : conditions) {
        bool matches = false;
        if (condition["all"].is_array() || condition["any"].is_array()) {
            matches = matchesRule(song,condition);
        } else {
            const auto expression = condition.get_object().value();
            if (expression.size() != 1) throw Error("Expected one comparison.");
            auto op = *expression.begin();
            const auto fields = op.value.get_object().value();
            if (fields.size() != 1) throw Error("Expected one field.");
            auto term = *fields.begin();
            if (term.key == "loved" && op.key == "is") {
                bool starred = !field(song,"starred").empty() || !field(song,"starredAt").empty();
                bool flag;
                if (!song["starred"].get_bool().get(flag)) starred = flag;
                matches = starred == term.value.get_bool().value();
            } else if (op.key == "contains") {
                matches = tangerine::matches(field(song,term.key),tangerine::wide(std::string(term.value.get_string().value())));
            } else if (op.key == "is") {
                const auto actual = song[term.key];
                matches = !actual.error() && simdjson::minify(actual.value_unsafe()) == simdjson::minify(term.value);
            } else throw Error("The imposter supports is and contains comparisons.");
        }
        if (all != matches) return !all;
    }
    return all;
}
}

std::string SmartPlaylists::render(const Playlist& playlist, bool tracks) const {
    simdjson::dom::parser definition, songParser;
    const auto body = definition.parse(playlist.body).value();
    std::vector<std::pair<std::string,const Entry*>> selected;
    if (body["rules"].is_object()) {
        const auto rules = body["rules"].get_object().value();
        auto sort = field(rules,"sort");
        bool descending = field(rules,"order") == "desc";
        if (!sort.empty() && sort.front() == '-') { descending = !descending; sort.erase(0,1); }
        if (sort == "dateLoved") sort = "starredAt";
        for (const auto& [key,entry] : music_.objects) {
            if (key.first != "song") continue;
            const auto song = songParser.parse(entry.data).value();
            if (matchesRule(song,rules)) selected.emplace_back(field(song,sort),&entry);
        }
        std::stable_sort(selected.begin(),selected.end(),[&](const auto& a,const auto& b) {
            return descending ? a.first > b.first : a.first < b.first;
        });
        uint64_t limit;
        if (!rules["limit"].get_uint64().get(limit) && limit && limit < selected.size()) selected.resize(static_cast<size_t>(limit));
    } else {
        for (const auto& song : playlist.songs) selected.emplace_back("", &music_.objects.at({"song",song}));
    }
    std::string result = simdjson::minify(body);
    result.pop_back();
    result += ",\"id\":" + jsonString(playlist.id) + ",\"ownerId\":\"fixture-owner\",\"sync\":false,\"songCount\":" +
              std::to_string(selected.size());
    if (tracks) {
        result += ",\"entry\":[";
        for (const auto& match : selected) {
            if (result.back() != '[') result += ',';
            result += match.second->data;
        }
        result += ']';
    }
    return result + "}";
}

std::string SmartPlaylists::save(const std::string& id, const std::string& body) {
    std::lock_guard lock(mutex_);
    if (!id.empty() && !lists_.count(id)) throw Error("Unknown smart playlist.");
    Playlist playlist{id.empty() ? "smart-" + tangerine::randomHex() : id,body,id.empty() ? std::vector<std::string>{} : lists_.at(id).songs};
    auto response = render(playlist,false);
    if (id.empty()) response = "{\"id\":" + jsonString(playlist.id) + "}";
    lists_[playlist.id] = std::move(playlist);
    return response;
}

std::string SmartPlaylists::get(const std::string& id, bool tracks) const {
    std::lock_guard lock(mutex_);
    auto found = lists_.find(id);
    return found == lists_.end() ? "" : render(found->second,tracks);
}

std::vector<std::string> SmartPlaylists::headers(const std::string& filter) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> result;
    simdjson::dom::parser parser;
    for (const auto& [id,playlist] : lists_)
        if (tangerine::matches(field(parser.parse(playlist.body).value(),"name"),tangerine::wide(filter)))
            result.push_back(render(playlist,false));
    return result;
}

size_t SmartPlaylists::append(const std::string& id, const std::string& body) {
    std::lock_guard lock(mutex_);
    auto& playlist = lists_.at(id);
    simdjson::dom::parser definition, payload;
    if (definition.parse(playlist.body)["rules"].is_object()) throw Error("Cannot edit smart playlist tracks.");
    std::vector<std::string> accepted;
    const auto ids = payload.parse(body)["ids"].get_array().value();
    for (auto value : ids) {
        std::string song(value.get_string().value());
        if (music_.objects.count({"song",song})) accepted.push_back(std::move(song));
    }
    playlist.songs.insert(playlist.songs.end(),accepted.begin(),accepted.end());
    return accepted.size();
}

std::vector<std::string> SmartPlaylists::containing(const std::string& song) const {
    std::lock_guard lock(mutex_);
    std::vector<std::string> playlists;
    for (const auto& [id,playlist] : lists_) {
        simdjson::dom::parser parser;
        const auto entries = parser.parse(render(playlist,true))["entry"].get_array().value();
        for (auto entry : entries)
            if (field(entry,"id")==song) playlists.push_back(render(playlist,false));
    }
    return playlists;
}
}
