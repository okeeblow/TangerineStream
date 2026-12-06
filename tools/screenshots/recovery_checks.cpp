#include "demo.hpp"
#include "storage/migrations.hpp"
#include "storage/store.hpp"
#include <fstream>
#include <iterator>

namespace demo {
namespace fs = std::filesystem;
using tangerine::IncompatibleLibrary;
using tangerine::ServerRecovery;
using tangerine::Store;

void makeFutureLibrary(const fs::path& file,const tangerine::Server* account) {
    if (fs::exists(file)) throw Error("The fixture needs a new database.");
    if (account) {
        Store store(file.parent_path());
        std::vector<tangerine::Server> accounts{*account};
        store.saveProfiles(accounts,256,false);
    }
    Database db(file,SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE);
    tangerine::migrateLibrary(db.get());
    db.exec("INSERT INTO servers(id,name,url,user,password,native,cache_favorites,configured) "
            "VALUES(10,'Removed account','http://127.0.0.1','removed','',0,0,0)");
    if (account) db.exec("ALTER TABLE servers RENAME COLUMN upgrade_favorites TO future_favorites_policy");
    else db.exec("INSERT INTO pending_listens(server,remote_id,listened_at_ms) VALUES(10,'unsent',1710000000000)");
    Query schema(db,"PRAGMA user_version");
    if (!schema.next()) throw Error("Missing library schema version.");
    db.exec("CREATE TABLE future_migration(value TEXT); INSERT INTO future_migration VALUES('preserved')");
    db.exec(("PRAGMA user_version="+std::to_string(schema.number()+1)).c_str());
}

namespace {
void require(bool condition,const std::string& why) {
    if (!condition) throw Error(why);
}

std::string contents(const fs::path& path) {
    std::ifstream input(path,std::ios::binary);
    require(input.is_open(),"Missing original library");
    return {std::istreambuf_iterator<char>(input),{}};
}

void expectIncompatible(const fs::path& directory,ServerRecovery mode,const char* message) {
    try { Store store(directory,mode); }
    catch (const IncompatibleLibrary& reason) {
        require(std::string(reason.what()).find(message)!=std::string::npos,
                std::string("Expected '")+message+"', got '"+reason.what()+"'");
        return;
    }
    throw Error("Opened an incompatible original library");
}

struct RecoveryCase {const char* name; const char* sql; const char* message;};
constexpr char pending[]="has pending listens";
constexpr char unknownQueue[]="cannot check the pending listens";
constexpr char accountFields[]="saved server addresses or sign-in details";
constexpr char enabled[]="cannot tell which server accounts are enabled";
constexpr char incomplete[]="cannot read all of your server sign-in details";
constexpr RecoveryCase cases[]{
    {"current pending listen","INSERT INTO pending_listens VALUES(1,1,'track',123)",pending},
    {"removed account pending listen","INSERT INTO pending_listens VALUES(1,10,'track',123)",pending},
    {"legacy pending listen","ALTER TABLE pending_listens RENAME TO reports; INSERT INTO reports VALUES(1,1,'track',123)",pending},
    {"second queue contains listens","CREATE TABLE reports(id); INSERT INTO reports VALUES(1)",pending},
    {"missing queue","DROP TABLE pending_listens",unknownQueue},
    {"queue is a view","DROP TABLE pending_listens; CREATE VIEW pending_listens AS SELECT 1",unknownQueue},
    {"missing login column","ALTER TABLE servers RENAME COLUMN user TO future_user",accountFields},
    {"missing configured column","ALTER TABLE servers RENAME COLUMN configured TO future_configured",enabled},
    {"unknown account state","UPDATE servers SET configured=2 WHERE configured=1",enabled},
    {"invalid account ID","UPDATE servers SET id=-1 WHERE configured=1",incomplete},
    {"missing username","UPDATE servers SET user='' WHERE configured=1",incomplete},
    {"embedded NUL in username","UPDATE servers SET user='name'||char(0)||'extra' WHERE configured=1",incomplete},
    {"missing password","UPDATE servers SET password='' WHERE configured=1",incomplete},
    {"invalid server address","UPDATE servers SET url='' WHERE configured=1","cannot read a saved server address"},
    {"invalid encrypted password","UPDATE servers SET password='deadbeef' WHERE configured=1","Windows could not read a saved server password"},
    {"unreadable account schema","ALTER TABLE servers RENAME COLUMN name TO future_name","could not read the server settings or listen queue"},
};

void checkSupportedLayouts(const fs::path& root,const tangerine::Server& account) {
    const auto seed=root/L"current";
    {
        Store store(seed);
        std::vector<tangerine::Server> accounts{account};
        store.saveProfiles(accounts,256,false);
    }
    const struct {const char* name; const char* edit;} mismatches[]{
        {"missing critical table","DROP TABLE server_libraries"},
        {"renamed setting","ALTER TABLE settings RENAME COLUMN value TO old_value"},
        {"missing search trigger","DROP TRIGGER track_search_insert"},
        {"missing search index","DROP INDEX tracks_linguistic"},
        {"incompatible view","DROP VIEW numbered_tracks; CREATE VIEW numbered_tracks AS SELECT 1 AS replacement"},
        {"earlier migration collision","PRAGMA user_version=12"},
    };
    for (const auto& test:mismatches) {
        const auto directory=root/test.name;
        fs::create_directory(directory);
        const auto file=directory/L"library.sqlite3";
        fs::copy_file(seed/L"library.sqlite3",file);
        { Database db(file,SQLITE_OPEN_READWRITE); db.exec(test.edit); }
        const auto original=contents(file);
        expectIncompatible(directory,ServerRecovery::automatic,"database layout");
        const auto separate=directory/Store::separateLibraryDirectory;
        require(!fs::exists(separate),"Created a separate library without confirmation");
        expectIncompatible(directory,ServerRecovery::confirmed,"database layout");
        require(Store(separate).server(1).user==account.user,"Lost account during separate library recovery");
        require(contents(file)==original,"Modified the mismatched library");
        std::cout<<"PASS recovery: "<<test.name<<std::endl;
    }

    const auto runtime=root/L"runtime";
    {
        Store store(runtime);
        (void)store.pendingListenCount(1);
        Database editor(store.databasePath(),SQLITE_OPEN_READWRITE);
        editor.exec("DROP TABLE pending_listens");
        bool handled=false;
        try { (void)store.pendingListenCount(1); }
        catch (const Error& error) {
            const std::string message=error.what();
            handled=message.find("Restart the player")!=message.npos && message.find("pending_listens")==message.npos;
        }
        require(handled,"A late schema error escaped the storage error handler");
    }
    expectIncompatible(runtime,ServerRecovery::automatic,"database layout");
    std::cout<<"PASS recovery: changed schema on an open connection and restart"<<std::endl;

    Database writer(seed/L"library.sqlite3",SQLITE_OPEN_READWRITE);
    writer.exec("BEGIN IMMEDIATE");
    bool busy=false;
    try { Store blocked(seed,ServerRecovery::automatic); }
    catch (const IncompatibleLibrary&) { throw Error("A busy library was mistaken for an incompatible library"); }
    catch (const Error& error) {
        busy=std::string(error.what()).find("library is busy")!=std::string::npos;
    }
    require(busy,"Expected the busy-library message while another connection held its write lock");
    writer.exec("ROLLBACK");
    require(Store(seed).servers().size()==1,"Could not reopen the library after releasing its write lock");
}

void checkPreviewUpgrade(const fs::path& root) {
    constexpr const char* migrations[]={
#include "migrations.inc"
    };
    const auto directory=root/L"album-numbering-preview";
    fs::create_directory(directory);
    const auto file=directory/L"library.sqlite3";
    {
        Database db(file,SQLITE_OPEN_READWRITE|SQLITE_OPEN_CREATE);
        for (size_t i=0;i<12;++i) db.exec(migrations[i]);
        db.exec("PRAGMA user_version=14;"
                "INSERT INTO servers(id,name,url,user,password,native,cache_favorites) VALUES(1,'Preview','http://127.0.0.1','preview','',0,0);"
                "INSERT INTO pending_listens(server,remote_id,listened_at_ms) VALUES(1,'preview-song',123)");
    }
    const auto incomplete=root/L"incomplete-upgrade";
    fs::create_directory(incomplete);
    const auto damaged=incomplete/L"library.sqlite3";
    fs::copy_file(file,damaged);
    { Database db(damaged,SQLITE_OPEN_READWRITE); db.exec("PRAGMA user_version=12; DROP TABLE lyrics"); }
    const auto original=contents(damaged);
    expectIncompatible(incomplete,ServerRecovery::automatic,"database layout");
    require(contents(damaged)==original,"A failed upgrade changed the original schema or version");
    for (int attempt=0;attempt<2;++attempt) {
        Store store(directory,ServerRecovery::automatic);
        require(store.pendingListenCount(1)==1 && store.servers().size()==1,"Lost the preview library during upgrade");
        Database db(file,SQLITE_OPEN_READONLY);
        Query library(db,"SELECT count(*) FROM server_libraries");
        require(library.next() && library.number()==0,"Preview schema did not upgrade");
    }
    require(!fs::exists(directory/Store::separateLibraryDirectory),"Diverted a recognized preview into recovery");
    std::cout<<"PASS recovery: renumbered preview upgraded with its account and pending listen"<<std::endl;
}
}

void checkRecovery(const std::string& origin,const std::string& user,const std::string& password) {
    tangerine::Server account;
    account.name="Recovery account";
    account.url=origin;
    account.user=user;
    account.password=password;
    account.cacheFavorites=true;
    account.metered={"mp3",96};
    const auto root=fs::temp_directory_path()/("TangerineRecovery-"+tangerine::randomHex());
    require(fs::create_directory(root),"Expected a new test directory");
    checkSupportedLayouts(root,account);
    checkPreviewUpgrade(root);
    const auto seed=root/L"library.sqlite3";
    makeFutureLibrary(seed,&account);
    for (const auto& test:cases) {
        try {
            const auto directory=root/test.name;
            fs::create_directory(directory);
            const auto file=directory/L"library.sqlite3";
            fs::copy_file(seed,file);
            { Database db(file,SQLITE_OPEN_READWRITE); db.exec(test.sql); }
            const auto original=contents(file);
            expectIncompatible(directory,ServerRecovery::automatic,test.message);
            const auto separate=directory/Store::separateLibraryDirectory;
            require(!fs::exists(separate),"Partial separate library appeared without confirmation");
            if (test.message==pending) {
                expectIncompatible(directory,ServerRecovery::confirmed,"newer version");
                Store recovered(separate);
                require(recovered.servers().size()==1 && recovered.pendingListenCount(1)==0 &&
                        recovered.pendingListenCount(10)==0,"Confirmed recovery copied the wrong accounts or listens");
            }
            require(contents(file)==original,"Recovery changed the original library");
            std::cout<<"PASS recovery: "<<test.name<<std::endl;
        } catch (const std::exception& error) {throw Error(std::string(test.name)+": "+error.what());}
    }
    const auto original=contents(seed);
    expectIncompatible(root,ServerRecovery::automatic,"newer version");
    const auto separate=root/Store::separateLibraryDirectory;
    {
        Store recovered(separate);
        auto accounts=recovered.servers();
        require(accounts.size()==1,"Expected only the configured account");
        auto saved=recovered.server(accounts.front().id);
        require(saved.id==1 && saved.name==account.name && saved.url==account.url && saved.user==user &&
                saved.password==password && saved.cacheFavorites && saved.metered.kbps==96 &&
                !saved.upgradeFavorites && recovered.rollingMiB()==256,"Incorrect recovered settings or password");
        tangerine::HttpClient http;
        auto api=http.connect(saved);
        api->ping();
        auto page=api->browse({tangerine::BrowseKind::albums,{},{}},{},0);
        require(!page.items.empty(),"Recovered credentials could not browse the imposter");
        recovered.setOfflineMode(true);
    }
    expectIncompatible(root,ServerRecovery::automatic,"newer version");
    require(Store(separate).offlineMode(),"Restart overwrote the existing separate profile");
    require(contents(seed)==original,"Automatic recovery changed the original library");
    std::cout<<"PASS recovery: empty queue, authenticated browse with recovered settings, and restart"<<std::endl;
}
} // namespace demo
