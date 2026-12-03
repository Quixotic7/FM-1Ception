#pragma once

#include <JuceHeader.h>
#include <map>
#include <set>
#include "FirmwareLibrary.h"
#include "ScreenCache.h"

namespace fm1c
{
//==============================================================================
// The library's Cloud: the community's FM-1 firmwares as mutant.cloud lists
// them (mutant.cloud/firmware.json: its tags, the bases firmwares are built on,
// each release's packages with their checksums), with what fm1-emu's list
// (github.com/joakimeriksson/fm1-emu, web/firmwares.json) has that it lacks: a
// package for a firmware it has none for, a firmware it does not list. The
// lists are fetched in the background and kept beside the library's file for
// when there is no network:
//
//   macOS    ~/Library/Application Support/Xfer Records/FM-1Ception/CloudCatalog.json (and -2),
//            CloudCatalog-failures.json (the last download error per row, until the list changes),
//            CloudCatalog-ignored.json (rows the user has hidden from the CLOUD tab)
//
// The Hub drops a firmware's old package when a new version comes, and
// fm1-emu's list is only remade now and then, so the Hub's own catalog
// (thefirmwarehub.com/catalog.json) is fetched with them: an entry of fm1-emu's
// the Hub lists gets the Hub's current version, package and checksum. A
// download that still fails tries what fm1-emu's page does (web/fwsc.js
// fetchPackage): the Hub's catalog again, then the .fwsc the entry's installer
// page links, or the one it keeps inside it (April OS).
//
// A download goes into the library's folder, in Cloud/ (a library with no
// folder gets ~/Documents/FM-1Ception/Firmwares), and joins the library at
// once with the entry's project page for its source URL. What comes back has
// to be an FM-1 package (fm1e_probe_package), and the Hub's own if it gave a
// checksum: a server's error page is not written anywhere.
//
// The native firmwares (.rfm1, run on wasm3) come from where RemoteFM1's site
// and iOS app get them: the site's catalog (remotefm1.com/catalog.json, each
// firmware's "rfm1": its file beside the catalog, its size and SHA-256), the
// RemoteFM1FW release they are published in (its .rfm1 assets, with GitHub's
// digests: what the site has yet to list) and that repository's cards (what a
// firmware the site has yet to list is). They are rows of their own ("rfm1/<id>"),
// never merged with a .fwsc's; one has to come back as the size and checksum
// listed, and as an .rfm1 this host runs (fm1e_probe_package).
//
// Message thread only (the fetches have threads of their own).
//==============================================================================
class CloudCatalog : public juce::ChangeBroadcaster,
                     private juce::ChangeListener,
                     private juce::AsyncUpdater
{
public:
    static constexpr const char* kListUrl = "https://mutant.cloud/firmware.json";
    static constexpr const char* kFillListUrl = "https://raw.githubusercontent.com/joakimeriksson/fm1-emu/master/web/firmwares.json";
    static constexpr const char* kSourcePage = "https://mutant.cloud";
    static constexpr const char* kHubCatalogUrl = "https://thefirmwarehub.com/catalog.json";
    static constexpr const char* kFolderName = "Cloud";
    /** RemoteFM1's catalog: its firmwares' .rfm1 builds, their files beside it. */
    static constexpr const char* kRfm1ListUrl = "https://remotefm1.com/catalog.json";
    /** The .rfm1s' catalog as people read it: a table of every one, its author, licence and source. */
    static constexpr const char* kRfm1SourcePage = "https://github.com/Quixotic7/RemoteFM1FW";
    /** The release the .rfm1s are published in (GitHub's API for it: its assets and their digests). */
    static constexpr const char* kRfm1ReleaseUrl = "https://api.github.com/repos/Quixotic7/RemoteFM1FW/releases/latest";
    /** What the release's firmwares are, by id (for those the site has yet to list). */
    static constexpr const char* kRfm1CardsUrl = "https://raw.githubusercontent.com/Quixotic7/RemoteFM1FW/main/catalog/catalog.json";
    /** The id an .rfm1's row has: this, then its manifest's id. */
    static constexpr const char* kRfm1Prefix = "rfm1/";

    struct Entry
    {
        /** A release with more than one package for the FM-1 is an entry for each: `name` and `id`
            then say which ("Tessera (1core)", "tessera/1core") but for the main one's. */
        juce::String id, name, version, author, license, about, repo, package, installer, hub;
        /** The variable its installer page keeps the package in, base64 (April OS). */
        juce::String embedded;
        /** The SHA-256 of `package` (hex), when its list or the Hub gave it. */
        juce::String sha256;
        /** M-VAVE's stock firmware: fm1-emu links its maker's download rather than hosting it. */
        bool bringYourOwn = false;
        /** M-VAVE's own firmware: the lists' entries for it are one. */
        bool stock = false;
        /** mutant.cloud's tags, the primary first, and the primary (else the Hub's kind) as a category. */
        juce::StringArray tags;
        FirmwareLibrary::Category category = FirmwareLibrary::Category::none;
        /** The firmware it is built on ("Felucca"), "" for its own code or none said. */
        juce::String base;
        /** One of the bases others are built on (mutant.cloud's "bases"). */
        bool isBase = false;
        juce::String homepage, date;
        /** Its artwork (an image's URL), "" for none. */
        juce::String card;
        /** Its other pages: "Try in browser", "Cheat sheet", ... */
        std::vector<std::pair<juce::String, juce::String>> links;
        bool beta = false, archived = false;
        /** Its list keeps its package current (mutant.cloud's): the Hub's does not replace it. */
        bool current = false;
        /** A native firmware (.rfm1): `package` is its file, `sha256` and `size` what it has to be. */
        bool rfm1 = false;
        /** A Fantasy CFW: an .rfm1 that runs only in hosts (more memory, the shared folder). */
        bool fantasy = false;
        /** Its size in bytes, when its list gives it (the .rfm1s'); 0 if not. */
        juce::int64 size = 0;

        /** id@version: what the library's Item::cloudId holds. */
        juce::String key() const { return id + "@" + version; }
        juce::String title() const { return version.isEmpty() ? name : name + " " + version; }
        /** Its name as the tables show it: a base's marked so. */
        juce::String shownName() const { return isBase ? name + FirmwareLibrary::kBaseMark : name; }
        /** What it is, for the tables: "Fantasy CFW", "RFM1 native" or "" (a .fwsc). */
        juce::String formatName() const { return fantasy ? "Fantasy CFW" : rfm1 ? "RFM1 native" : juce::String(); }
        juce::String fileName() const;
        /** Its card on the FM-1 Firmware Hub, "" if it has none. */
        juce::String hubPage() const;
        bool downloadable() const { return package.isNotEmpty() || (embedded.isNotEmpty() && installer.isNotEmpty()); }
    };

    /** One of the Hub's firmwares, and its current package ("" if it lists none). */
    struct HubPackage
    {
        juce::String url, version, sha256;
        juce::String name, author, about, repo;
        /** Its artwork on the Hub (an image's URL), "" for none. */
        juce::String card;
        FirmwareLibrary::Category category = FirmwareLibrary::Category::none;
    };
    using HubIndex = std::map<juce::String, HubPackage>;

    /** lists: where the lists are fetched from, the first the one shown and the rest filling in what
        it lacks (a file:// URL is allowed, and then so are packages on disk); hub: the Hub's catalog
        (an empty URL for none). */
    CloudCatalog (FirmwareLibrary&, juce::File cache,
                  std::vector<juce::URL> lists = { juce::URL (kListUrl), juce::URL (kFillListUrl), juce::URL (kRfm1ListUrl),
                                                   juce::URL (kRfm1ReleaseUrl), juce::URL (kRfm1CardsUrl) },
                  juce::URL hub = juce::URL (kHubCatalogUrl));
    ~CloudCatalog() override;

    static juce::File defaultCache();
    /** Reads mutant.cloud's firmware.json (its firmwares for the FM-1), fm1-emu's firmwares.json, or
        one of the .rfm1 feeds (RemoteFM1's catalog, the RemoteFM1FW release, its cards: their paths
        taken from `at`, where it was fetched); false (and why) if it is none of them. */
    static bool parse (const juce::String& json, std::vector<Entry>&, juce::String& error, const juce::URL& at = {});
    /** The first list's entries, and what the others have that it lacks: a package for one of its
        with none (the same project, else the same name), an entry it does not have. An .rfm1's row
        is matched only by another .rfm1's of its id (a newer version's package replacing its), and
        one left with nothing to download (a card alone) is dropped. */
    static std::vector<Entry> merge (std::vector<std::vector<Entry>>);
    /** Reads the Hub's catalog.json, its packages' paths taken from `at` (where it was fetched). */
    static bool parseHub (const juce::String& json, const juce::URL& at, HubIndex&, juce::String& error);
    /** Each entry the Hub lists (by its id for it, else its project), with its card on the Hub and,
        unless its list keeps its package current, the Hub's package and version now. */
    static void applyHub (std::vector<Entry>&, const HubIndex&);
    /** The Hub's kind ("synth", "groove", ...; ambient), or a tag, as a category. */
    static FirmwareLibrary::Category categoryOfKind (const juce::String& kind, bool ambient);
    /** What the lists say of a firmware in the library: the entry it was downloaded as, else the one
        (or the Hub firmware) whose package it is byte for byte, else the one its file is named for. */
    FirmwareLibrary::Listing describe (const FirmwareLibrary::Item&) const;
    /** The .fwsc paths a page or script names (M-VAVE's own FM-1.fwsc not among them). */
    static juce::StringArray packagesNamedIn (const juce::String& text);
    /** The scripts a page loads (src="....js"). */
    static juce::StringArray scriptsIn (const juce::String& text);
    /** The base64 text a page keeps in `variable = "..."`, "" if none. */
    static juce::String embeddedIn (const juce::String& text, const juce::String& variable);
    /** `path` (absolute, //host/..., /..., or relative) from the page at `base`. */
    static juce::String resolve (const juce::URL& base, const juce::String& path);

    const std::vector<Entry>& entries() const { return list; }
    const Entry* find (const juce::String& key) const;
    /** When the list shown was fetched (the kept copy's time until a fetch comes back). */
    juce::Time getFetched() const { return fetched; }
    bool isFetching() const { return fetching; }
    /** Why the last fetch failed, "" if it did not. */
    juce::String getFetchError() const { return fetchError; }
    /** Why the Hub's catalog could not be had with it, "" if it was. */
    juce::String getHubError() const { return hubError; }
    /** Fetches the list again in the background. */
    void refresh();
    /** Fetches it if this process has not yet. */
    void refreshOnce();

    /** Hidden from the CLOUD tab: this release (`id@version`) or every release of this list id. */
    bool isIgnored (const Entry&) const;
    void ignoreVersion (const Entry&);
    void ignoreTitle (const Entry&);

    enum class Status { get, downloading, inLibrary, update, installerOnly, failed };
    Status statusOf (const Entry&) const;
    /** The last download's failure for it. */
    juce::String failureOf (const Entry&) const;
    /** Its download in the library, if it is there. */
    juce::File fileOf (const Entry&) const;
    /** Where downloads go: Cloud/ in the library's folder (none if that is not there). */
    juce::File downloadFolder() const;

    using Done = std::function<void (const juce::File&, const juce::String& error)>;
    /** Downloads it into the library (setting the library's folder if it has none); `then` gets
        its file, or "" and why not. */
    void download (const Entry&, Done then = {});

    /** Its package, fetched as download() fetches it but kept nowhere (for a look at its screens
        before it is downloaded). Blocks: a background thread's. "" or why none came. */
    juce::String fetchBytes (const Entry&, juce::MemoryBlock&) const;
    /** Its package's digest as the library reads one (FirmwareLibrary::Item::digest), from its
        checksum: "" if none was given. */
    static juce::String digestOf (const Entry&);
    /** Its artwork, else the Hub's (an image's URL), "" if it has none. */
    juce::String cardOf (const Entry&) const;
    juce::String cardOf (const FirmwareLibrary::Item&) const;
    /** What the lists say of it, as the library is told of what it has (FirmwareLibrary::describe). */
    FirmwareLibrary::Listing listingOf (const Entry&) const;

    /** Waits here for the fetches, taking in what they bring: for a test, with no message loop. */
    bool waitForIdle (int timeoutMs);

private:
    struct PersistedFailure
    {
        juce::String fingerprint, message;
        juce::int64 when = 0;
    };
    struct Got
    {
        juce::MemoryBlock bytes;
        juce::String url, version, sha256;
    };
    static juce::String fetch (const juce::URL&, juce::MemoryBlock&, size_t maxBytes, const std::atomic<bool>& quit);
    /** The package for it by any of the ways there are, "" or why none came. */
    juce::String fetchPackage (const Entry&, Got&) const;
    bool fetchable (const juce::String& url) const;
    juce::File hubCache() const { return cache.getSiblingFile (cache.getFileNameWithoutExtension() + "-hub.json"); }
    /** Where the list `index` of `sources` is kept: the first in `cache`. */
    juce::File cacheOf (size_t index) const;
    void keepHub() const;
    void rebuildNames();
    void describeLibrary();
    FirmwareLibrary::Listing listingOf (const juce::String& hubId, const HubPackage&) const;
    void loadCache();
    struct Fetched
    {
        juce::String json, error;
    };
    void takeLists (const std::vector<Fetched>&, const HubIndex*);
    void remerge (const HubIndex&);
    /** The app's library gets SHRUB.fwsc from shrub.audio, kept at the version the site publishes. */
    void ensureLocalShrub();
    void finished (const Entry&, const juce::File&, const juce::String& version, const juce::String& url,
                   const juce::String& sha256, const juce::String& error);
    juce::File failuresPath() const;
    static juce::String fingerprintOf (const Entry&);
    void loadPersistedFailures();
    void savePersistedFailures() const;
    /** Drops stale rows, merges what's left into `failures`, invalidates a row whose list metadata changed. */
    void mergePersistedFailures();
    juce::File ignoredPath() const;
    void loadIgnored();
    void saveIgnored() const;
    void clearFailure (const juce::String& key);
    void rememberFailure (const Entry& e, const juce::String& error);
    void reindex();
    void post (std::function<void()>);
    void handleAsyncUpdate() override;
    void changeListenerCallback (juce::ChangeBroadcaster*) override;

    FirmwareLibrary& library;
    const juce::File cache;
    const std::vector<juce::URL> sources;
    const juce::URL hubSource;
    /** Each source's entries as last read, and them merged (what is shown). */
    std::vector<std::vector<Entry>> lists;
    std::vector<Entry> list;
    HubIndex hubIndex;
    juce::Time fetched;
    juce::String fetchError, hubError;
    bool fetching = false, fetchedThisRun = false;
    int inFlight = 0;

    // for describe: the entries by id and by their Hub id; them ("list:<id>"), then the Hub's
    // ("hub:<id>"), by checksum and by name
    std::map<juce::String, size_t> entryById, entryByHub;
    std::map<juce::String, juce::String> refBySha;
    std::map<juce::String, juce::String> nameRefs;
    std::map<juce::String, juce::File> byKey;
    /** A release of an entry's firmware in the library, other than the one its list has now. */
    struct Held
    {
        juce::File file;
        juce::String version;
        /** Downloaded as it, or its bytes one of its packages; not its file's name alone. */
        bool exact = false;
    };
    std::map<juce::String, std::vector<Held>> heldById;
    /** The newest release of it in the library at least as new as its list's, if there is one. */
    const Held* heldCurrent (const Entry&) const;
    /** Its version to compare against: its list's, else the one in its package's file name ("latest"). */
    static juce::String comparableVersion (const Entry&);
    std::map<juce::String, std::vector<Done>> downloading;
    std::map<juce::String, juce::String> failures;
    std::map<juce::String, PersistedFailure> persistedFailures;
    bool persistedDirty = false;
    std::set<juce::String> ignoredVersions, ignoredTitles;
    bool ignoredDirty = false;

    std::atomic<bool> quitting { false };
    juce::CriticalSection postLock;
    std::vector<std::function<void()>> posted;
    juce::ThreadPool pool { juce::ThreadPoolOptions{}.withThreadName ("FM-1Ception Cloud").withNumberOfThreads (3) };

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (CloudCatalog)
};

/** The process's library and its Cloud: hold a juce::SharedResourcePointer<SharedFirmwareLibrary>. */
struct SharedFirmwareLibrary
{
    FirmwareLibrary library { FirmwareLibrary::defaultDatabase() };
    CloudCatalog cloud { library, CloudCatalog::defaultCache() };
    ScreenCache screens { ScreenCache::defaultFolder() };
};
} // namespace fm1c
