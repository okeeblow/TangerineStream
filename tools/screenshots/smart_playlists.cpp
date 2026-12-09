#include "smart_playlists.hpp"
#include <algorithm>
#include <sstream>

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
              std::to_string(selected.size()) + ",\"updatedAt\":" + jsonString(std::to_string(playlist.revision));
    if (playlist.uploaded) result += ",\"uploadedImage\":\"fixture.png\"";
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
    if (!id.empty()) {
        playlist.revision = lists_.at(id).revision + 1;
        playlist.uploaded = lists_.at(id).uploaded;
    }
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
    if (!accepted.empty()) ++playlist.revision;
    return accepted.size();
}

std::string SmartPlaylists::entries(const std::string& id, int start, int end, bool single) const {
    std::lock_guard lock(mutex_);
    const auto& songs = lists_.at(id).songs;
    std::string rows = "[";
    for (int i = std::max(start,0); i < end && size_t(i) < songs.size(); ++i) {
        simdjson::dom::parser parser;
        auto track = parser.parse(music_.objects.at({"song",songs[i]}).data).value();
        auto row = "{\"id\":" + jsonString(std::to_string(i+1)) + ",\"mediaFileId\":" + jsonString(songs[i]) +
            ",\"title\":" + jsonString(field(track,"title")) + ",\"artist\":" + jsonString(field(track,"artist")) + "}";
        if (single) return row;
        if (rows.size() > 1) rows += ',';
        rows += row;
    }
    return single ? "" : rows + "]";
}

void SmartPlaylists::editEntry(const std::string& id, int position, int destination) {
    std::lock_guard lock(mutex_);
    auto& playlist = lists_.at(id);
    auto& songs = playlist.songs;
    if (position < 1 || size_t(position)>songs.size() || destination<0 || size_t(destination)>songs.size())
        throw Error("Invalid playlist position.");
    auto song = songs[position-1];
    songs.erase(songs.begin()+position-1);
    if (destination) songs.insert(songs.begin()+destination-1,std::move(song));
    ++playlist.revision;
}

bool SmartPlaylists::erase(const std::string& id) {
    std::lock_guard lock(mutex_);
    return lists_.erase(id) != 0;
}

std::string SmartPlaylists::importM3U(const std::string& m3u) {
    std::lock_guard lock(mutex_);
    Playlist playlist{"smart-" + tangerine::randomHex(), {}, {}};
    std::istringstream input(m3u);
    std::string line, name, paths;
    while (std::getline(input,line)) {
        if (line.ends_with('\r')) line.pop_back();
        if (line.starts_with("#PLAYLIST:")) name = line.substr(10);
        if (!line.starts_with("/music/") || !line.ends_with(".flac")) continue;
        auto song = line.substr(7,line.size()-12);
        if (!music_.objects.count({"song",song})) continue;
        playlist.songs.push_back(std::move(song));
        paths += line + "\n";
    }
    playlist.body = "{\"name\":" + jsonString(name) + "}";
    lists_[playlist.id] = std::move(playlist);
    return "#EXTM3U\n#PLAYLIST:" + name + "\n" + paths;
}

void SmartPlaylists::artwork(const std::string& id, bool uploaded) {
    std::lock_guard lock(mutex_);
    auto& playlist = lists_.at(id);
    playlist.uploaded = uploaded;
    ++playlist.revision;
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
