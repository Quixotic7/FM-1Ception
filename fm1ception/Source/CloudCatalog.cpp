#include "CloudCatalog.h"
#include "fm1ception_engine.h"
#include <algorithm>
#include <cstring>
#include <optional>
#include <set>

namespace fm1c
{
namespace
{
constexpr size_t kMaxList = 4u << 20, kMaxHub = 16u << 20, kMaxPage = 16u << 20, kMaxPackage = 32u << 20;
constexpr int kTimeoutMs = 20000;
/** nameRefs' key for an .rfm1's name: this, then the name. */
constexpr const char* kRfm1NameKey = "rfm1|";

juce::String hostOf (const juce::URL& u)
{
    return u.isLocalFile() ? juce::String ("this computer") : u.getDomain();
}

/** fm1e_probe_package's digest of it (the first half of its SHA-256), "" if it is no package. */
juce::String packageDigest (const juce::MemoryBlock& b)
{
    char identity[64] {}, name[256] {}, digest[64] {};
    if (fm1e_probe_package ((const uint8_t*) b.getData(), b.getSize(), identity, sizeof (identity), name, sizeof (name),
                            digest, sizeof (digest)) != 0)
        return {};
    return juce::String::fromUTF8 (digest);
}

bool isPathChar (juce::juce_wchar c)
{
    return juce::CharacterFunctions::isLetterOrDigit (c) || c == '_' || c == '.' || c == '/' || c == '-';
}

bool isBase64Char (juce::juce_wchar c)
{
    return juce::CharacterFunctions::isLetterOrDigit (c) || c == '+' || c == '/' || c == '=';
}

juce::String textOf (const juce::var& x)
{
    return x.isString() || x.isInt() || x.isInt64() || x.isDouble() ? x.toString().trim() : juce::String();
}

/** A project's page as one key: "owner/name" for GitHub's, else the URL, lower case. */
juce::String repoKey (const juce::String& url)
{
    auto s = url.trim().toLowerCase();
    s = s.fromFirstOccurrenceOf ("://", false, false).isNotEmpty() ? s.fromFirstOccurrenceOf ("://", false, false) : s;
    if (s.startsWith ("www."))
        s = s.substring (4);
    if (s.startsWith ("github.com/"))
        s = s.substring (11);
    while (s.endsWith ("/"))
        s = s.dropLastCharacters (1);
    if (s.endsWith (".git"))
        s = s.dropLastCharacters (4);
    return s;
}

/** Why these bytes are not the package an entry names: "" if they are (an FM-1 package, or for an
    .rfm1's row an .rfm1 this host runs, at its listed size). */
juce::String packageProblem (const CloudCatalog::Entry& e, const juce::MemoryBlock& b, const juce::String& host)
{
    char identity[64] {}, name[256] {}, digest[64] {};
    const bool ok = fm1e_probe_package ((const uint8_t*) b.getData(), b.getSize(), identity, sizeof (identity), name,
                                        sizeof (name), digest, sizeof (digest)) == 0;
    const bool isRfm1 = FirmwareLibrary::isRfm1Identity (juce::String::fromUTF8 (identity));
    if (! e.rfm1)
        return ok && ! isRfm1 ? juce::String() : "What " + host + " sent is not an FM-1 firmware package";
    if (e.size > 0 && (juce::int64) b.getSize() != e.size)
        return "What " + host + " sent is not the .rfm1 its list names (" + juce::String ((juce::int64) b.getSize())
             + " bytes, not " + juce::String (e.size) + ")";
    if (! ok)
        return "What " + host + " sent will not run here: " + juce::String::fromUTF8 (name);
    return isRfm1 ? juce::String() : "What " + host + " sent is not an .rfm1";
}

/** A digest (or GitHub's "sha256:..."), as 64 hex digits; "" if it is none. */
juce::String sha256Of (const juce::String& s)
{
    const auto hex = s.fromFirstOccurrenceOf ("sha256:", false, true).isNotEmpty() ? s.fromFirstOccurrenceOf ("sha256:", false, true) : s;
    return hex.length() == 64 && hex.containsOnly ("0123456789abcdefABCDEF") ? hex.toLowerCase() : juce::String();
}

/** "elasticat" -> "Elasticat", "after_images" -> "After Images": a name for an .rfm1 its list does
    not name (its manifest names it once it is downloaded). */
juce::String nameOfId (const juce::String& id)
{
    juce::StringArray words;
    words.addTokens (id, "_", {});
    for (auto& w : words)
        w = w.substring (0, 1).toUpperCase() + w.substring (1);
    return words.joinIntoString (" ");
}

/** A firmware's id from its .rfm1's name, "<id>-<version>.rfm1" as RemoteFM1FW names them; empty for another name. */
juce::String rfm1IdOf (const juce::String& fileName)
{
    if (! fileName.endsWithIgnoreCase (FirmwareLibrary::kRfm1Suffix))
        return {};
    const auto id = fileName.upToFirstOccurrenceOf ("-", false, false);
    return id.isNotEmpty() && id.containsOnly ("abcdefghijklmnopqrstuvwxyz0123456789_") ? id : juce::String();
}

/** RemoteFM1's catalog.json: its firmwares that have an .rfm1 ("rfm1": its file beside the catalog,
    its size and SHA-256; "virtual" for a Fantasy CFW). */
bool readRfm1Site (const juce::var& v, const juce::URL& at, std::vector<CloudCatalog::Entry>& out)
{
    const auto* firmwares = v["firmwares"].getArray();
    if (firmwares == nullptr || ! v.hasProperty ("fwCatalog"))
        return false;
    const juce::URL base (at.isEmpty() ? juce::URL (CloudCatalog::kRfm1ListUrl) : at);
    for (const auto& e : *firmwares)
    {
        const auto& r = e["rfm1"];
        if (! r.isObject())
            continue;
        CloudCatalog::Entry x;
        x.rfm1 = true;
        // its file's name, as the release and the cards know it ("after_images"), where the site's own id
        // may differ ("afterimages"): one firmware, one row
        const auto file = textOf (r["url"]).isNotEmpty() ? textOf (r["url"]) : textOf (r["file"]);
        const auto fromFile = rfm1IdOf (file.fromLastOccurrenceOf ("/", false, false));
        x.id = CloudCatalog::kRfm1Prefix + (fromFile.isNotEmpty() ? fromFile : textOf (e["id"]));
        x.name = textOf (e["name"]);
        x.version = textOf (r["version"]).isNotEmpty() ? textOf (r["version"]) : textOf (e["version"]);
        x.author = textOf (e["authorFull"]).isNotEmpty() ? textOf (e["authorFull"]) : textOf (e["author"]);
        x.license = textOf (e["license"]);
        x.about = textOf (e["what"]).isNotEmpty() ? textOf (e["what"]) : textOf (e["tag"]);
        x.repo = textOf (e["repo"]).isNotEmpty() ? "https://github.com/" + textOf (e["repo"]) : textOf (e["source"]);
        x.homepage = textOf (e["site"]);
        x.category = FirmwareLibrary::categoryFromName (textOf (e["category"]));
        if (x.category != FirmwareLibrary::Category::none)
            x.tags.add (FirmwareLibrary::categoryName (x.category).toLowerCase());
        x.beta = (bool) e.getProperty ("beta", false);
        x.fantasy = (bool) r.getProperty ("virtual", false);
        if (file.isNotEmpty())
            x.package = CloudCatalog::resolve (base, file);
        x.sha256 = sha256Of (textOf (r["sha256"]));
        x.size = (juce::int64) r.getProperty ("size", 0);
        if (const auto image = textOf (e["image"]); image.isNotEmpty())
            x.card = CloudCatalog::resolve (base, image);
        for (const auto& [label, key] : { std::pair { "Play in browser", "play" }, { "Editor", "editor" }, { "Release", "release" } })
            if (const auto url = textOf (e[key]); url.startsWithIgnoreCase ("http"))
                x.links.push_back ({ label, url });
        if (textOf (e["id"]).isEmpty() || x.package.isEmpty())
            continue;
        if (x.name.isEmpty())
            x.name = nameOfId (textOf (e["id"]));
        out.push_back (std::move (x));
    }
    return true;
}

/** A GitHub release (its API's JSON): its .rfm1 assets, "<id>-<version>.rfm1", with their digests. */
bool readRfm1Release (const juce::var& v, std::vector<CloudCatalog::Entry>& out)
{
    const auto* assets = v["assets"].getArray();
    if (assets == nullptr || ! v.hasProperty ("tag_name"))
        return false;
    for (const auto& a : *assets)
    {
        const auto name = textOf (a["name"]);
        const auto url = textOf (a["browser_download_url"]);
        if (! name.endsWithIgnoreCase (FirmwareLibrary::kRfm1Suffix) || url.isEmpty())
            continue;
        const auto stem = name.dropLastCharacters ((int) std::strlen (FirmwareLibrary::kRfm1Suffix));
        const auto id = rfm1IdOf (name);
        if (id.isEmpty())
            continue;
        CloudCatalog::Entry x;
        x.rfm1 = true;
        x.id = CloudCatalog::kRfm1Prefix + id;
        x.name = nameOfId (id);
        x.version = stem.fromFirstOccurrenceOf ("-", false, false);
        x.package = url;
        x.sha256 = sha256Of (textOf (a["digest"]));
        x.size = (juce::int64) a.getProperty ("size", 0);
        out.push_back (std::move (x));
    }
    return true;
}

/** RemoteFM1FW's catalog/catalog.json: what each firmware is, by id (no packages: rows of their own
    only where they fill in an .rfm1's). */
bool readRfm1Cards (const juce::var& v, const juce::URL& at, std::vector<CloudCatalog::Entry>& out)
{
    const auto* firmwares = v["firmwares"].getDynamicObject();
    if (firmwares == nullptr || ! v.hasProperty ("schema"))
        return false;
    const juce::URL base (at.isEmpty() ? juce::URL (CloudCatalog::kRfm1CardsUrl) : at);
    for (const auto& [key, c] : firmwares->getProperties())
    {
        CloudCatalog::Entry x;
        x.rfm1 = true;
        x.id = CloudCatalog::kRfm1Prefix + key.toString();
        x.name = textOf (c["name"]).isNotEmpty() ? textOf (c["name"]) : nameOfId (key.toString());
        x.author = textOf (c["author"]);
        x.about = textOf (c["what"]);
        x.category = FirmwareLibrary::categoryFromName (textOf (c["category"]));
        if (const auto url = textOf (c["hub_meta"]["image"]["url"]); url.startsWithIgnoreCase ("http"))
            x.card = url;
        else if (const auto image = textOf (c["image"]); image.isNotEmpty())
            x.card = CloudCatalog::resolve (base, image);
        out.push_back (std::move (x));
    }
    return true;
}

bool readEmu (const juce::var& v, std::vector<CloudCatalog::Entry>& out)
{
    const auto* firmwares = v["firmwares"].getArray();
    if (firmwares == nullptr)
        return false;
    std::set<juce::String> keys;
    for (const auto& e : *firmwares)
    {
        if (! e.isObject())
            continue;
        auto text = [&e] (const char* name) { return e[name].isString() ? e[name].toString().trim() : juce::String(); };
        CloudCatalog::Entry x;
        x.id = text ("id");
        x.name = text ("name");
        x.version = text ("version");
        x.author = text ("author");
        x.license = text ("license");
        x.about = text ("about");
        x.repo = text ("repo");
        x.installer = text ("installer");
        x.hub = text ("hub");
        x.embedded = text ("embedded");
        x.bringYourOwn = (bool) e.getProperty ("byo", false);
        x.stock = x.bringYourOwn;
        x.package = text ("package");
        if (x.package.isEmpty())
            x.package = text ("download");
        if (x.id.isEmpty() || x.name.isEmpty() || ! keys.insert (x.key()).second)
            continue;
        out.push_back (std::move (x));
    }
    return true;
}

/** mutant.cloud's firmware.json: its firmwares for the FM-1, an entry for each package the FM-1
    takes in its release (M-VAVE's stock firmware among another's not one). */
bool readMutant (const juce::var& v, std::vector<CloudCatalog::Entry>& out)
{
    const auto* entries = v["entries"].getArray();
    if (entries == nullptr)
        return false;
    std::map<juce::String, juce::String> baseNames, nameById;
    std::set<juce::String> baseRepos, stockProducts;
    if (const auto* bases = v["bases"].getDynamicObject())
        for (const auto& [key, b] : bases->getProperties())
        {
            baseNames[key.toString()] = textOf (b["name"]);
            if (const auto r = textOf (b["repo"]); r.isNotEmpty())
                baseRepos.insert (repoKey (r));
        }
    auto fwscOf = [] (const juce::var& e)
    {
        std::vector<juce::var> fwsc;
        if (const auto* assets = e["release"]["assets"].getArray())
            for (const auto& a : *assets)
                if (textOf (a["name"]).endsWithIgnoreCase (FirmwareLibrary::kSuffix) && textOf (a["url"]).isNotEmpty())
                    fwsc.push_back (a);
        return fwsc;
    };
    for (const auto& e : *entries)
    {
        nameById[textOf (e["id"])] = textOf (e["name"]);
        if ((bool) e.getProperty ("stock", false))
            for (const auto& a : fwscOf (e))
                stockProducts.insert (textOf (a["product"]));
    }

    std::set<juce::String> keys;
    for (const auto& e : *entries)
    {
        if (textOf (e["kind"]) != "firmware")
            continue;
        const auto* devices = e["devices"].getArray();
        if (devices == nullptr || ! devices->contains ("fm1"))
            continue;
        CloudCatalog::Entry x;
        x.id = textOf (e["id"]);
        x.name = textOf (e["name"]);
        if (x.id.isEmpty() || x.name.isEmpty())
            continue;
        x.current = true;
        x.stock = e.getProperty ("stock", false);
        x.author = textOf (e["author"]);
        x.license = textOf (e["license"]);
        x.about = textOf (e["description"]);
        if (const auto r = textOf (e["repo"]); r.isNotEmpty())
            x.repo = r.contains ("://") ? r : "https://github.com/" + r;
        x.homepage = textOf (e["homepage"]);
        if (const auto* tags = e["tags"].getArray())
            for (const auto& t : *tags)
                x.tags.addIfNotAlreadyThere (textOf (t));
        x.tags.removeEmptyStrings();
        if (const auto primary = textOf (e["primaryTag"]); primary.isNotEmpty())
        {
            x.tags.removeString (primary);
            x.tags.insert (0, primary);
        }
        if (! x.tags.isEmpty())
            x.category = FirmwareLibrary::categoryFromName (x.tags[0]);
        x.isBase = x.repo.isNotEmpty() && baseRepos.count (repoKey (x.repo)) != 0;
        if (const auto base = textOf (e["base"]); base.isNotEmpty() && base != "original")
        {
            x.base = baseNames[base].isNotEmpty() ? baseNames[base] : nameById[base].isNotEmpty() ? nameById[base] : base;
            if (FirmwareLibrary::normalise (x.base) == FirmwareLibrary::normalise (x.name))
                x.base = {};
        }
        x.card = textOf (e["card"]);
        if (x.card.isEmpty() && ! (bool) e.getProperty ("coverIsScreen", false))
            x.card = textOf (e["cover"]);
        if (x.card.isEmpty())
            x.card = textOf (e["image"]);
        if (const auto* links = e["links"].getArray())
            for (const auto& l : *links)
                if (const auto label = textOf (l["label"]), url = textOf (l["url"]); label.isNotEmpty() && url.isNotEmpty())
                    x.links.push_back ({ label, url });
        for (const auto& [label, url] : x.links)
            if (label.containsIgnoreCase ("install") && x.installer.isEmpty())
                x.installer = url;
        const auto& release = e["release"];
        x.beta = (bool) e.getProperty ("beta", false) || (bool) release.getProperty ("prerelease", false);
        x.archived = e.getProperty ("archived", false);
        x.version = textOf (release["version"]);
        if (x.version.length() > 1 && (x.version[0] == 'v' || x.version[0] == 'V') && juce::CharacterFunctions::isDigit (x.version[1]))
            x.version = x.version.substring (1);
        x.date = textOf (release["date"]);

        // the FM-1's packages: by their product's name, else not the SMK-37's by their file's
        std::vector<juce::var> fm1;
        for (const auto& a : fwscOf (e))
        {
            const auto product = textOf (a["product"]);
            const auto file = textOf (a["name"]).toLowerCase();
            const bool forFm1 = product.isNotEmpty() ? product.startsWith ("FM-1_")
                                                     : ! (file.contains ("smk37") || file.contains ("smk-37") || file.contains ("mke") || file.contains ("elite"));
            if (forFm1 && ((bool) e.getProperty ("stock", false) || stockProducts.count (product) == 0))
                fm1.push_back (a);
        }

        auto add = [&out, &keys] (CloudCatalog::Entry&& entry)
        {
            if (keys.insert (entry.key()).second)
                out.push_back (std::move (entry));
        };
        if (fm1.empty())
        {
            add (std::move (x));
            continue;
        }

        // which each is: what its file's name says beyond the firmware's own and its version
        juce::StringArray own;
        own.addTokens (x.id + " " + x.name, " -_", {});
        for (auto& w : own)
            w = FirmwareLibrary::normalise (w);
        own.add (FirmwareLibrary::normalise (x.id));
        own.add (FirmwareLibrary::normalise (x.name));
        own.add ("fm1");
        own.removeEmptyStrings();
        struct Package
        {
            juce::var asset;
            juce::String label;
            bool versioned;
        };
        std::vector<Package> packages;
        for (const auto& a : fm1)
        {
            const auto file = textOf (a["name"]);
            auto stem = file.dropLastCharacters ((int) std::strlen (FirmwareLibrary::kSuffix));
            const bool versioned = x.version.isNotEmpty() && stem.contains (x.version);
            if (x.version.isNotEmpty())
                stem = stem.replace ("v" + x.version, "").replace (x.version, "");
            juce::StringArray words;
            words.addTokens (stem, " -_", {});
            words.removeEmptyStrings();
            juce::StringArray kept;
            for (const auto& w : words)
            {
                const auto n = FirmwareLibrary::normalise (w);
                if (n.isNotEmpty() && ! own.contains (n)
                    && ! (n.length() >= 3 && (FirmwareLibrary::normalise (x.id).contains (n) || FirmwareLibrary::normalise (x.name).contains (n))))
                    kept.add (w);
            }
            const auto label = fm1.size() > 1 ? kept.joinIntoString ("-") : juce::String();
            const auto same = std::find_if (packages.begin(), packages.end(), [&label] (const Package& p) { return p.label == label; });
            if (same == packages.end())
                packages.push_back ({ a, label, versioned });
            else if (versioned && ! same->versioned)
                *same = { a, label, versioned };
        }
        for (const auto& p : packages)
        {
            auto y = x;
            y.package = textOf (p.asset["url"]);
            y.sha256 = textOf (p.asset["sha256"]).toLowerCase();
            if (p.label.isNotEmpty())
            {
                y.id = x.id + "/" + FirmwareLibrary::normalise (p.label);
                y.name = x.name + " (" + p.label + ")";
            }
            add (std::move (y));
        }
    }
    return true;
}
} // namespace

//==============================================================================
juce::String CloudCatalog::Entry::fileName() const
{
    return juce::File::createLegalFileName (title()).trim() + (rfm1 ? FirmwareLibrary::kRfm1Suffix : FirmwareLibrary::kSuffix);
}

juce::String CloudCatalog::Entry::hubPage() const
{
    return hub.isEmpty() ? juce::String() : "https://thefirmwarehub.com/#fw-" + juce::URL::addEscapeChars (hub, true);
}

juce::File CloudCatalog::defaultCache()
{
    return FirmwareLibrary::defaultDatabase().getSiblingFile ("CloudCatalog.json");
}

bool CloudCatalog::parse (const juce::String& json, std::vector<Entry>& out, juce::String& error, const juce::URL& at)
{
    out.clear();
    juce::var v;
    if (const auto r = juce::JSON::parse (json, v); r.failed() || ! v.isObject())
    {
        error = "The list is not JSON" + (r.failed() ? ": " + r.getErrorMessage() : juce::String());
        return false;
    }
    if (! readRfm1Site (v, at, out) && ! readRfm1Release (v, out) && ! readRfm1Cards (v, at, out)
        && ! readMutant (v, out) && ! readEmu (v, out))
    {
        error = "The list has no firmwares in it";
        return false;
    }
    if (out.empty())
    {
        error = "The list has no firmwares in it";
        return false;
    }
    error = {};
    return true;
}

bool CloudCatalog::parseHub (const juce::String& json, const juce::URL& at, HubIndex& out, juce::String& error)
{
    out.clear();
    juce::var v;
    const auto r = juce::JSON::parse (json, v);
    const auto* firmwares = v["firmwares"].getArray();
    if (r.failed() || firmwares == nullptr)
    {
        error = "The Hub's catalog is not one";
        return false;
    }
    auto text = [] (const juce::var& x) { return x.isString() || x.isInt() || x.isDouble() ? x.toString().trim() : juce::String(); };
    for (const auto& e : *firmwares)
    {
        const auto id = text (e["id"]);
        if (id.isEmpty())
            continue;
        HubPackage p;
        if (const auto pkg = text (e["pkg"]); pkg.isNotEmpty())
            p.url = resolve (at, pkg);
        p.version = text (e["version"]);
        p.sha256 = text (e["sha256"]).toLowerCase();
        p.name = text (e["name"]);
        p.author = text (e["author"]);
        p.about = text (e["what"]);
        const auto repo = text (e["repo"]);
        p.repo = repo.contains ("://") ? repo : repo.isNotEmpty() ? "https://github.com/" + repo : text (e["site"]);
        if (const auto card = text (e["card"]); card.isNotEmpty())
            p.card = resolve (at, card);
        const auto& kind = e["kind"];
        p.category = categoryOfKind (kind.isArray() && kind.size() > 0 ? kind[0].toString() : text (kind),
                                     (bool) e.getProperty ("ambient", false));
        out[id] = std::move (p);
    }
    error = {};
    return true;
}

std::vector<CloudCatalog::Entry> CloudCatalog::merge (std::vector<std::vector<Entry>> sources)
{
    std::vector<Entry> out;
    std::set<juce::String> keys;
    std::map<juce::String, size_t> byRepo, byName;
    std::optional<size_t> stockAt;
    std::map<juce::String, size_t> rfm1At;
    for (size_t n = 0; n < sources.size(); ++n)
    {
        const auto before = out.size();
        for (auto& e : sources[n])
        {
            if (e.rfm1)
            {
                // an .rfm1's row: only another .rfm1's of its id is it
                if (const auto at = rfm1At.find (e.id); at != rfm1At.end())
                {
                    auto& to = out[at->second];
                    const bool newer = e.downloadable() && to.downloadable()
                                    && FirmwareLibrary::compareVersions (e.version, to.version).value_or (0) > 0;
                    if (e.downloadable() && (! to.downloadable() || newer))
                    {
                        keys.erase (to.key());
                        to.package = e.package;
                        to.version = e.version;
                        to.sha256 = e.sha256;
                        to.size = e.size;
                        keys.insert (to.key());
                    }
                    for (auto [field, from] : { std::pair { &to.author, &e.author }, { &to.about, &e.about },
                                                { &to.license, &e.license }, { &to.repo, &e.repo }, { &to.card, &e.card } })
                        if (field->isEmpty())
                            *field = *from;
                    if (to.category == FirmwareLibrary::Category::none)
                        to.category = e.category;
                    // (a release's asset knows no name: a card's or the site's is better)
                    if (to.name == nameOfId (to.id.fromFirstOccurrenceOf (kRfm1Prefix, false, false)) && e.name.isNotEmpty())
                        to.name = e.name;
                    to.fantasy = to.fantasy || e.fantasy;
                    continue;
                }
                if (keys.insert (e.key()).second)
                {
                    rfm1At.emplace (e.id, out.size());
                    out.push_back (std::move (e));
                }
                continue;
            }
            if (n > 0)
            {
                std::optional<size_t> match;
                if (e.stock && stockAt.has_value())
                    match = stockAt;
                else if (const auto r = byRepo.find (repoKey (e.repo)); r != byRepo.end())
                    match = r->second;
                else if (const auto byN = byName.find (FirmwareLibrary::normalise (e.name)); byN != byName.end())
                    match = byN->second;
                if (match.has_value())
                {
                    auto& to = out[*match];
                    if (! to.downloadable() && e.downloadable())
                    {
                        to.package = e.package;
                        to.embedded = e.embedded;
                        if (e.installer.isNotEmpty())
                            to.installer = e.installer;
                        to.version = e.version;
                        to.sha256 = e.sha256;
                        to.bringYourOwn = e.bringYourOwn;
                        to.current = false;
                        keys.insert (to.key());
                    }
                    for (auto [field, from] : { std::pair { &to.hub, &e.hub }, { &to.author, &e.author }, { &to.about, &e.about },
                                                { &to.license, &e.license }, { &to.repo, &e.repo } })
                        if (field->isEmpty())
                            *field = *from;
                    continue;
                }
            }
            if (keys.insert (e.key()).second)
                out.push_back (std::move (e));
        }
        // a list's own entries are never one another's: only what came before is matched
        for (auto i = before; i < out.size(); ++i)
        {
            if (out[i].rfm1)
                continue;
            if (const auto r = repoKey (out[i].repo); r.isNotEmpty())
                byRepo.emplace (r, i);
            byName.emplace (FirmwareLibrary::normalise (out[i].name), i);
            if (out[i].stock && ! stockAt.has_value())
                stockAt = i;
        }
    }
    // a card with no .rfm1 to go with it is nothing to show
    out.erase (std::remove_if (out.begin(), out.end(), [] (const Entry& e) { return e.rfm1 && ! e.downloadable(); }), out.end());
    return out;
}

void CloudCatalog::applyHub (std::vector<Entry>& entries, const HubIndex& index)
{
    std::map<juce::String, juce::String> byRepo;
    for (const auto& [id, p] : index)
        if (const auto r = repoKey (p.repo); r.isNotEmpty())
            byRepo.emplace (r, id);
    for (auto& e : entries)
    {
        if (e.rfm1)
            continue;
        if (e.hub.isEmpty())
            if (const auto h = byRepo.find (repoKey (e.repo)); h != byRepo.end() && repoKey (e.repo).isNotEmpty())
                e.hub = h->second;
        if (e.hub.isEmpty() || (e.current && e.package.isNotEmpty()))
            continue;
        const auto it = index.find (e.hub);
        if (it == index.end() || it->second.url.isEmpty())
            continue;
        e.package = it->second.url;
        if (it->second.version.isNotEmpty())
            e.version = it->second.version;
        e.sha256 = it->second.sha256;
    }
}

juce::String CloudCatalog::resolve (const juce::URL& base, const juce::String& path)
{
    if (path.contains ("://"))
        return path;
    const auto b = base.toString (false).upToFirstOccurrenceOf ("#", false, false);
    const auto scheme = b.upToFirstOccurrenceOf ("://", false, false);
    if (path.startsWith ("//"))
        return scheme + ":" + path;
    if (path.startsWith ("/"))
        return scheme + "://" + base.getDomain() + path;
    auto rel = path;
    while (rel.startsWith ("./"))
        rel = rel.substring (2);
    return b.upToLastOccurrenceOf ("/", true, false) + rel;
}

juce::StringArray CloudCatalog::packagesNamedIn (const juce::String& text)
{
    juce::StringArray names;
    const auto t = text.toStdString();
    auto lowerAt = [&t] (size_t i) { return (char) std::tolower ((unsigned char) t[i]); };
    for (size_t at = 0; at + 5 <= t.size(); ++at)
    {
        if (t[at] != '.' || lowerAt (at + 1) != 'f' || lowerAt (at + 2) != 'w' || lowerAt (at + 3) != 's' || lowerAt (at + 4) != 'c')
            continue;
        const size_t end = at + 5;
        if (end < t.size() && (std::isalnum ((unsigned char) t[end]) || t[end] == '_' || t[end] == '-'))
            continue;
        size_t start = at;
        while (start > 0 && isPathChar ((juce::juce_wchar) (unsigned char) t[start - 1]))
            --start;
        const auto name = juce::String (t.substr (start, end - start));
        const auto file = name.fromLastOccurrenceOf ("/", false, false);
        if (file.length() > 5 && ! file.equalsIgnoreCase ("FM-1.fwsc"))
            names.addIfNotAlreadyThere (name);
    }
    return names;
}

juce::String CloudCatalog::embeddedIn (const juce::String& text, const juce::String& variable)
{
    const auto t = text.toStdString(), v = variable.toStdString();
    if (v.empty())
        return {};
    for (auto at = t.find (v); at != std::string::npos; at = t.find (v, at + v.size()))
    {
        auto p = at + v.size();
        auto skipSpace = [&t, &p] { while (p < t.size() && std::isspace ((unsigned char) t[p])) ++p; };
        skipSpace();
        if (p >= t.size() || t[p] != '=')
            continue;
        ++p;
        skipSpace();
        if (p >= t.size() || (t[p] != '"' && t[p] != '\''))
            continue;
        const char quote = t[p++];
        const auto start = p;
        while (p < t.size() && isBase64Char ((juce::juce_wchar) (unsigned char) t[p]))
            ++p;
        if (p < t.size() && t[p] == quote && p > start)
            return juce::String (t.substr (start, p - start));
    }
    return {};
}

juce::StringArray CloudCatalog::scriptsIn (const juce::String& text)
{
    juce::StringArray srcs;
    const auto t = text.toStdString();
    for (auto at = t.find ("src=\""); at != std::string::npos; at = t.find ("src=\"", at + 5))
    {
        const auto end = t.find ('"', at + 5);
        if (end == std::string::npos)
            break;
        const auto src = juce::String (t.substr (at + 5, end - at - 5));
        const auto path = src.upToFirstOccurrenceOf ("?", false, false);
        if (path.endsWithIgnoreCase (".js") || path.endsWithIgnoreCase (".mjs"))
            srcs.addIfNotAlreadyThere (src);
    }
    return srcs;
}

//==============================================================================
juce::File CloudCatalog::failuresPath() const
{
    return cache.getSiblingFile (cache.getFileNameWithoutExtension() + "-failures.json");
}

juce::File CloudCatalog::ignoredPath() const
{
    return cache.getSiblingFile (cache.getFileNameWithoutExtension() + "-ignored.json");
}

void CloudCatalog::loadIgnored()
{
    ignoredVersions.clear();
    ignoredTitles.clear();
    const auto path = ignoredPath();
    if (! path.existsAsFile())
        return;
    const auto v = juce::JSON::parse (path.loadFileAsString());
    if (const auto* a = v["versions"].getArray())
        for (const auto& x : *a)
            if (const auto s = x.toString().trim(); s.isNotEmpty())
                ignoredVersions.insert (s);
    if (const auto* a = v["titles"].getArray())
        for (const auto& x : *a)
            if (const auto s = x.toString().trim().toLowerCase(); s.isNotEmpty())
                ignoredTitles.insert (s);
}

void CloudCatalog::saveIgnored() const
{
    if (! ignoredDirty)
        return;
    juce::Array<juce::var> vers, ids;
    for (const auto& k : ignoredVersions)
        vers.add (k);
    for (const auto& k : ignoredTitles)
        ids.add (k);
    auto* top = new juce::DynamicObject();
    top->setProperty ("versions", vers);
    top->setProperty ("titles", ids);
    if (ignoredPath().getParentDirectory().createDirectory())
        ignoredPath().replaceWithText (juce::JSON::toString (juce::var (top), true));
    const_cast<CloudCatalog*> (this)->ignoredDirty = false;
}

static juce::String titleKeyOf (const CloudCatalog::Entry& e)
{
    if (e.id.isNotEmpty())
        return e.id.trim().toLowerCase();
    return e.name.trim().toLowerCase();
}

bool CloudCatalog::isIgnored (const Entry& e) const
{
    if (ignoredTitles.count (titleKeyOf (e)) > 0)
        return true;
    return ignoredVersions.count (e.key()) > 0;
}

void CloudCatalog::ignoreVersion (const Entry& e)
{
    if (ignoredVersions.insert (e.key()).second)
    {
        ignoredDirty = true;
        saveIgnored();
        sendChangeMessage();
    }
}

void CloudCatalog::ignoreTitle (const Entry& e)
{
    const auto key = titleKeyOf (e);
    if (key.isEmpty())
        return;
    if (ignoredTitles.insert (key).second)
    {
        ignoredDirty = true;
        saveIgnored();
        sendChangeMessage();
    }
}

juce::String CloudCatalog::fingerprintOf (const Entry& e)
{
    return e.id + "|" + e.version + "|" + e.package + "|" + e.sha256 + "|" + e.embedded + "|" + e.installer + "|" + e.hub;
}

void CloudCatalog::loadPersistedFailures()
{
    persistedFailures.clear();
    const auto path = failuresPath();
    if (! path.existsAsFile())
        return;
    const auto v = juce::JSON::parse (path.loadFileAsString());
    const auto* a = v["failures"].getArray();
    if (a == nullptr)
        return;
    for (const auto& x : *a)
    {
        if (! x.isObject())
            continue;
        const auto key = x["key"].toString();
        const auto fp = x["fingerprint"].toString();
        const auto msg = x["message"].toString();
        if (key.isEmpty() || msg.isEmpty())
            continue;
        PersistedFailure p;
        p.fingerprint = fp;
        p.message = msg;
        p.when = (juce::int64) x["when"];
        persistedFailures[key] = std::move (p);
    }
}

void CloudCatalog::savePersistedFailures() const
{
    if (! persistedDirty)
        return;
    juce::Array<juce::var> rows;
    for (const auto& [key, p] : persistedFailures)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("key", key);
        o->setProperty ("fingerprint", p.fingerprint);
        o->setProperty ("message", p.message);
        o->setProperty ("when", p.when);
        rows.add (juce::var (o));
    }
    auto* top = new juce::DynamicObject();
    top->setProperty ("failures", rows);
    if (failuresPath().getParentDirectory().createDirectory())
        failuresPath().replaceWithText (juce::JSON::toString (juce::var (top), true));
    const_cast<CloudCatalog*> (this)->persistedDirty = false;
}

void CloudCatalog::mergePersistedFailures()
{
    if (list.empty())
    {
        if (! persistedFailures.empty() || ! failures.empty())
        {
            persistedFailures.clear();
            failures.clear();
            persistedDirty = true;
        }
        return;
    }

    std::map<juce::String, Entry> rowByKey;
    for (const auto& e : list)
        rowByKey[e.key()] = e;

    for (auto it = persistedFailures.begin(); it != persistedFailures.end();)
    {
        const auto at = rowByKey.find (it->first);
        if (at == rowByKey.end() || it->second.fingerprint != fingerprintOf (at->second))
        {
            it = persistedFailures.erase (it);
            persistedDirty = true;
        }
        else
            ++it;
    }

    for (auto it = failures.begin(); it != failures.end();)
    {
        if (rowByKey.find (it->first) == rowByKey.end())
            it = failures.erase (it);
        else
            ++it;
    }

    for (const auto& [key, p] : persistedFailures)
        failures[key] = p.message;
}

void CloudCatalog::clearFailure (const juce::String& key)
{
    failures.erase (key);
    if (persistedFailures.erase (key) != 0)
        persistedDirty = true;
}

void CloudCatalog::rememberFailure (const Entry& e, const juce::String& error)
{
    if (error.isEmpty())
        return;
    PersistedFailure p;
    p.fingerprint = fingerprintOf (e);
    p.message = error;
    p.when = juce::Time::getCurrentTime().toMilliseconds();
    persistedFailures[e.key()] = std::move (p);
    failures[e.key()] = error;
    persistedDirty = true;
}

//==============================================================================
CloudCatalog::CloudCatalog (FirmwareLibrary& lib, juce::File c, std::vector<juce::URL> l, juce::URL h)
    : library (lib), cache (std::move (c)), sources (std::move (l)), hubSource (std::move (h)), lists (sources.size())
{
    loadCache();
    reindex();
    library.addChangeListener (this);
    ensureLocalShrub();
}

CloudCatalog::~CloudCatalog()
{
    quitting = true;
    pool.removeAllJobs (true, 30000);
    cancelPendingUpdate();
    savePersistedFailures();
    saveIgnored();
    library.removeChangeListener (this);
}

juce::File CloudCatalog::cacheOf (size_t index) const
{
    return index == 0 ? cache : cache.getSiblingFile (cache.getFileNameWithoutExtension() + "-" + juce::String ((int) index + 1) + ".json");
}

void CloudCatalog::loadCache()
{
    loadPersistedFailures();
    loadIgnored();
    if (! cache.existsAsFile())
        return;
    juce::String error;
    if (! hubSource.isEmpty() && hubCache().existsAsFile())
        parseHub (hubCache().loadFileAsString(), hubSource, hubIndex, error);
    for (size_t i = 0; i < sources.size(); ++i)
        if (cacheOf (i).existsAsFile())
            parse (cacheOf (i).loadFileAsString(), lists[i], error, sources[i]);
    remerge (hubIndex);
    mergePersistedFailures();
    if (! list.empty())
        fetched = cache.getLastModificationTime();
}

void CloudCatalog::remerge (const HubIndex& hub)
{
    list = merge (lists);
    applyHub (list, hub);
    // The remote lists' SHRUB has no package of its own. Ours is the file shrub.audio publishes,
    // kept in the local library (ensureLocalShrub), so the Cloud row would only be a duplicate.
    list.erase (std::remove_if (list.begin(), list.end(), [] (const Entry& e)
    {
        return FirmwareLibrary::normalise (e.id) == "shrub" || FirmwareLibrary::normalise (e.name) == "shrub";
    }), list.end());
}

void CloudCatalog::ensureLocalShrub()
{
    // Tests build a catalog from a copy of the lists and must not fetch or write the user's library.
    if (cache != defaultCache())
        return;
    auto root = library.getRoot();
    if (root == juce::File())
    {
        root = FirmwareLibrary::defaultRoot();
        if (! root.createDirectory())
            return;
        library.setRoot (root);
    }
    const auto dest = root.getChildFile ("SHRUB.fwsc");
    const auto stamp = root.getChildFile ("SHRUB.fwsc.version");
    ++inFlight;
    pool.addJob ([this, dest, stamp]
    {
        auto done = [this] (const juce::File& file, const juce::String& version)
        {
            post ([this, file, version]
            {
                --inFlight;
                if (file.existsAsFile())
                    library.adopt (file, "shrub@" + version, "https://shrub.audio/");
            });
        };
        if (quitting)
            return done ({}, {});
        juce::MemoryBlock meta;
        const auto metaError = fetch (juce::URL ("https://shrub.audio/editor/build.json"), meta, 1u << 16, quitting);
        const auto version = metaError.isEmpty() ? textOf (juce::JSON::parse (meta.toString())["firmware"]).trim() : juce::String();
        if (version.isEmpty() || quitting)
            return done ({}, {});
        if (dest.existsAsFile() && stamp.existsAsFile() && stamp.loadFileAsString().trim() == version)
            return done (dest, version);
        juce::MemoryBlock pkg;
        auto error = fetch (juce::URL ("https://shrub.audio/editor/firmware/SHRUB.fwsc"), pkg, kMaxPackage, quitting);
        if (error.isEmpty() && packageDigest (pkg).isEmpty())
            error = "shrub.audio did not send an FM-1 package";
        if (error.isEmpty())
        {
            juce::TemporaryFile tmp (dest);
            if (! tmp.getFile().replaceWithData (pkg.getData(), pkg.getSize()) || ! tmp.overwriteTargetFileWithTemporary())
                error = "Could not write " + dest.getFullPathName();
            else if (! stamp.replaceWithText (version + "\n"))
                error = "Could not write " + stamp.getFullPathName();
        }
        done (error.isEmpty() ? dest : juce::File(), error.isEmpty() ? version : juce::String());
    });
}

const CloudCatalog::Entry* CloudCatalog::find (const juce::String& key) const
{
    for (const auto& e : list)
        if (e.key() == key)
            return &e;
    return nullptr;
}

bool CloudCatalog::fetchable (const juce::String& url) const
{
    if (url.startsWithIgnoreCase ("https://") || url.startsWithIgnoreCase ("http://"))
        return true;
    // a list on disk (a test's) may point at packages on disk; one from the network may not
    return ! sources.empty() && sources.front().isLocalFile() && url.startsWithIgnoreCase ("file://");
}

juce::String CloudCatalog::fetch (const juce::URL& url, juce::MemoryBlock& out, size_t maxBytes, const std::atomic<bool>& quit)
{
    int status = 0;
    auto in = url.createInputStream (juce::URL::InputStreamOptions (juce::URL::ParameterHandling::inAddress)
                                         .withConnectionTimeoutMs (kTimeoutMs)
                                         .withNumRedirectsToFollow (8)
                                         .withExtraHeaders ("User-Agent: FM-1Ception")
                                         .withStatusCode (&status));
    if (in == nullptr)
        return "Could not reach " + hostOf (url);
    if (! url.isLocalFile() && (status < 200 || status >= 300))
        return hostOf (url) + " answered " + juce::String (status);

    out.reset();
    juce::HeapBlock<char> buffer (65536);
    for (;;)
    {
        if (quit)
            return "Stopped";
        const int n = in->read (buffer.get(), 65536);
        if (n <= 0)
            break;
        out.append (buffer.get(), (size_t) n);
        if (out.getSize() > maxBytes)
            return "What " + hostOf (url) + " sent is far too big";
    }
    if (out.getSize() == 0)
        return hostOf (url) + " sent nothing";
    return {};
}

juce::String CloudCatalog::fetchBytes (const Entry& e, juce::MemoryBlock& out) const
{
    Got got;
    const auto error = fetchPackage (e, got);
    out = std::move (got.bytes);
    return error;
}

juce::String CloudCatalog::digestOf (const Entry& e)
{
    return e.sha256.length() >= 32 ? e.sha256.substring (0, 32).toLowerCase() : juce::String();
}

juce::String CloudCatalog::cardOf (const Entry& e) const
{
    if (e.card.isNotEmpty())
        return e.card;
    const auto it = hubIndex.find (e.hub);
    return it != hubIndex.end() ? it->second.card : juce::String();
}

juce::String CloudCatalog::cardOf (const FirmwareLibrary::Item& item) const
{
    const auto& ref = item.listing.ref;
    const auto id = ref.fromFirstOccurrenceOf (":", false, false);
    if (ref.startsWith ("list:"))
    {
        const auto e = entryById.find (id);
        return e != entryById.end() ? cardOf (list[e->second]) : juce::String();
    }
    const auto it = ref.startsWith ("hub:") ? hubIndex.find (id) : hubIndex.end();
    return it != hubIndex.end() ? it->second.card : juce::String();
}

juce::String CloudCatalog::fetchPackage (const Entry& e, Got& got) const
{
    juce::StringArray why;
    auto tryUrl = [&] (const juce::String& url)
    {
        if (! fetchable (url))
        {
            why.add ("Its package is not on the web: " + url);
            return false;
        }
        juce::MemoryBlock bytes;
        if (const auto error = fetch (juce::URL (url), bytes, kMaxPackage, quitting); error.isNotEmpty())
        {
            why.add (error);
            return false;
        }
        if (const auto problem = packageProblem (e, bytes, hostOf (juce::URL (url))); problem.isNotEmpty())
        {
            why.add (problem);
            return false;
        }
        got.bytes = std::move (bytes);
        got.url = url;
        return true;
    };
    auto page = [&] (const juce::String& url, juce::String& text)
    {
        juce::MemoryBlock bytes;
        const auto error = fetchable (url) ? fetch (juce::URL (url), bytes, kMaxPage, quitting) : "Not on the web: " + url;
        if (error.isNotEmpty())
            why.add (error);
        text = bytes.toString();
        return error.isEmpty();
    };

    // April OS: its installer page keeps it, base64
    if (e.embedded.isNotEmpty() && e.installer.isNotEmpty())
    {
        if (juce::String text; page (e.installer, text))
        {
            juce::MemoryOutputStream out;
            const auto b64 = embeddedIn (text, e.embedded);
            if (b64.isNotEmpty() && juce::Base64::convertFromBase64 (out, b64) && packageDigest (out.getMemoryBlock()).isNotEmpty())
            {
                got.bytes = out.getMemoryBlock();
                got.url = e.installer;
                return {};
            }
            why.add (hostOf (juce::URL (e.installer)) + "'s page keeps no package in " + e.embedded);
        }
    }

    if (e.package.isNotEmpty() && tryUrl (e.package))
    {
        got.sha256 = e.sha256;
        return {};
    }

    // gone from the Hub since the catalog was read: a newer version replaced it
    if (e.hub.isNotEmpty() && ! hubSource.isEmpty())
    {
        juce::MemoryBlock bytes;
        HubIndex index;
        juce::String error;
        if (fetch (hubSource, bytes, kMaxHub, quitting).isEmpty() && parseHub (bytes.toString(), hubSource, index, error))
            if (const auto it = index.find (e.hub);
                it != index.end() && it->second.url.isNotEmpty() && it->second.url != e.package && tryUrl (it->second.url))
            {
                got.version = it->second.version;
                got.sha256 = it->second.sha256;
                return {};
            }
    }

    // the .fwsc its installer page links now, in the page or in a script it loads
    if (e.installer.isNotEmpty() && e.embedded.isEmpty())
    {
        if (juce::String text; page (e.installer, text))
        {
            auto names = packagesNamedIn (text);
            juce::URL base (e.installer);
            if (names.isEmpty())
            {
                for (const auto& src : scriptsIn (text))
                {
                    const auto script = resolve (base, src);
                    if (juce::String js; page (script, js))
                        if (names = packagesNamedIn (js); ! names.isEmpty())
                        {
                            base = juce::URL (script);
                            break;
                        }
                }
            }
            for (const auto& n : names)
                if (tryUrl (resolve (base, n)))
                    return {};
            if (names.isEmpty())
                why.add (hostOf (juce::URL (e.installer)) + "'s installer page names no package");
        }
    }

    if (why.isEmpty())
        return "There is no package to download: it installs from its own page";
    why.removeDuplicates (false);
    return why.joinIntoString ("; then ");
}

void CloudCatalog::post (std::function<void()> f)
{
    {
        const juce::ScopedLock sl (postLock);
        posted.push_back (std::move (f));
    }
    triggerAsyncUpdate();
}

void CloudCatalog::handleAsyncUpdate()
{
    std::vector<std::function<void()>> now;
    {
        const juce::ScopedLock sl (postLock);
        now.swap (posted);
    }
    for (auto& f : now)
        f();
}

bool CloudCatalog::waitForIdle (int timeoutMs)
{
    const auto end = juce::Time::getMillisecondCounter() + (juce::uint32) timeoutMs;
    while (inFlight > 0 && juce::Time::getMillisecondCounter() < end)
    {
        handleUpdateNowIfNeeded();
        if (inFlight > 0)
            juce::Thread::sleep (5);
    }
    return inFlight == 0;
}

//==============================================================================
void CloudCatalog::refresh()
{
    if (fetching)
        return;
    fetching = true;
    fetchedThisRun = true;
    ++inFlight;
    sendChangeMessage();
    pool.addJob ([this, urls = sources, hubUrl = hubSource]
    {
        std::vector<Fetched> got;
        for (const auto& url : urls)
        {
            juce::MemoryBlock bytes;
            auto error = fetch (url, bytes, kMaxList, quitting);
            got.push_back ({ bytes.toString(), std::move (error) });
        }
        juce::MemoryBlock hubBytes;
        juce::String hubFetchError;
        if (! hubUrl.isEmpty())
            hubFetchError = fetch (hubUrl, hubBytes, kMaxHub, quitting);
        post ([this, results = std::move (got), hubJson = hubBytes.toString(), hubFetchError]
        {
            --inFlight;
            fetching = false;
            fetchError = results.empty() ? juce::String() : results.front().error;
            hubError = hubFetchError;
            HubIndex index;
            juce::String hubParseError;
            const bool hubRead = ! hubSource.isEmpty() && hubFetchError.isEmpty()
                              && parseHub (hubJson, hubSource, index, hubParseError);
            if (hubRead)
            {
                hubIndex = std::move (index);
                keepHub();
            }
            else if (hubError.isEmpty() && ! hubSource.isEmpty())
            {
                hubError = hubParseError;
            }
            takeLists (results, hubRead ? &hubIndex : nullptr);
            sendChangeMessage();
        });
    });
}

void CloudCatalog::keepHub() const
{
    // kept small: what applyHub uses
    juce::Array<juce::var> kept;
    for (const auto& [id, p] : hubIndex)
    {
        auto* o = new juce::DynamicObject();
        o->setProperty ("id", id);
        o->setProperty ("pkg", p.url);
        o->setProperty ("version", p.version);
        o->setProperty ("sha256", p.sha256);
        o->setProperty ("name", p.name);
        o->setProperty ("author", p.author);
        o->setProperty ("what", p.about);
        o->setProperty ("repo", p.repo);
        if (p.card.isNotEmpty())
            o->setProperty ("card", p.card);
        if (p.category != FirmwareLibrary::Category::none)
            o->setProperty ("kind", FirmwareLibrary::categoryName (p.category).toLowerCase());
        kept.add (juce::var (o));
    }
    auto* top = new juce::DynamicObject();
    top->setProperty ("firmwares", kept);
    if (hubCache().getParentDirectory().createDirectory())
        hubCache().replaceWithText (juce::JSON::toString (juce::var (top), true));
}

void CloudCatalog::refreshOnce()
{
    if (! fetchedThisRun)
        refresh();
}

void CloudCatalog::takeLists (const std::vector<Fetched>& got, const HubIndex* hub)
{
    bool any = false;
    for (size_t i = 0; i < got.size() && i < lists.size(); ++i)
    {
        if (got[i].error.isNotEmpty())
            continue;
        std::vector<Entry> parsed;
        juce::String error;
        if (! parse (got[i].json, parsed, error, sources[i]))
        {
            if (i == 0)
                fetchError = error;
            continue;
        }
        lists[i] = std::move (parsed);
        if (cacheOf (i).getParentDirectory().createDirectory())
            cacheOf (i).replaceWithText (got[i].json);
        if (i == 0)
            fetched = juce::Time::getCurrentTime();
        any = true;
    }
    if (! any && hub == nullptr)
        return;
    remerge (hub != nullptr ? *hub : hubIndex);
    mergePersistedFailures();
    reindex();
    savePersistedFailures();
}

//==============================================================================
void CloudCatalog::changeListenerCallback (juce::ChangeBroadcaster*)
{
    reindex();
    sendChangeMessage();
}

FirmwareLibrary::Category CloudCatalog::categoryOfKind (const juce::String& kind, bool ambient)
{
    using C = FirmwareLibrary::Category;
    if (ambient || kind.equalsIgnoreCase ("ambient"))
        return C::generative;
    if (kind.equalsIgnoreCase ("groove"))
        return C::groovebox;
    if (const auto c = FirmwareLibrary::categoryFromName (kind); c != C::none)
        return c;
    return kind.isNotEmpty() ? C::utility : C::none;
}

void CloudCatalog::rebuildNames()
{
    entryById.clear();
    entryByHub.clear();
    refBySha.clear();
    nameRefs.clear();
    for (size_t i = 0; i < list.size(); ++i)
    {
        entryById.emplace (list[i].id, i);
        if (list[i].hub.isNotEmpty())
            entryByHub.emplace (list[i].hub, i);
        if (const auto d = digestOf (list[i]); d.isNotEmpty())
            refBySha.emplace (d, "list:" + list[i].id);
        // (an .rfm1's name is a name for .rfm1s alone: a .fwsc of that name is not its)
        nameRefs.emplace (juce::String (list[i].rfm1 ? kRfm1NameKey : "") + FirmwareLibrary::normalise (list[i].name),
                          "list:" + list[i].id);
    }
    for (const auto& [id, p] : hubIndex)
    {
        if (p.sha256.length() >= 32)
            refBySha.emplace (p.sha256.substring (0, 32), "hub:" + id);
        nameRefs.emplace (FirmwareLibrary::normalise (p.name), "hub:" + id);
    }
    nameRefs.erase (juce::String());
    nameRefs.erase (juce::String (kRfm1NameKey));
}

FirmwareLibrary::Listing CloudCatalog::listingOf (const Entry& e) const
{
    FirmwareLibrary::Listing l;
    l.ref = "list:" + e.id;
    l.name = e.name;
    l.version = e.version;
    l.author = e.author;
    l.about = e.about;
    l.repo = e.repo;
    l.category = e.category;
    if (const auto it = hubIndex.find (e.hub); it != hubIndex.end() && l.category == FirmwareLibrary::Category::none)
        l.category = it->second.category;
    l.tags = e.tags;
    l.base = e.base;
    l.isBase = e.isBase;
    return l;
}

FirmwareLibrary::Listing CloudCatalog::listingOf (const juce::String& hubId, const HubPackage& p) const
{
    if (const auto it = entryByHub.find (hubId); it != entryByHub.end())
        return listingOf (list[it->second]);
    FirmwareLibrary::Listing l;
    l.ref = "hub:" + hubId;
    l.name = p.name.isNotEmpty() ? p.name : hubId;
    l.version = p.version;
    l.author = p.author;
    l.about = p.about;
    l.repo = p.repo;
    l.category = p.category;
    return l;
}

FirmwareLibrary::Listing CloudCatalog::describe (const FirmwareLibrary::Item& it) const
{
    using How = FirmwareLibrary::Listing::How;
    if (it.cloudId.isNotEmpty())
        if (const auto e = entryById.find (it.cloudId.upToLastOccurrenceOf ("@", false, false)); e != entryById.end())
        {
            auto l = listingOf (list[e->second]);
            l.how = How::download;
            l.version = it.cloudId.fromLastOccurrenceOf ("@", false, false);
            return l;
        }
    if (it.digest.length() >= 32)
        if (const auto h = refBySha.find (it.digest.toLowerCase().substring (0, 32)); h != refBySha.end())
        {
            const auto id = h->second.fromFirstOccurrenceOf (":", false, false);
            FirmwareLibrary::Listing l;
            if (h->second.startsWith ("list:"))
            {
                l = listingOf (list[entryById.at (id)]);
            }
            else
            {
                const auto& p = hubIndex.at (id);
                l = listingOf (id, p);
                l.version = p.version;
            }
            l.how = How::checksum;
            return l;
        }

    // its file's name: the longest run of its first words that is a firmware's name
    juce::StringArray words;
    words.addTokens (it.file.getFileNameWithoutExtension(), " _-()[]", {});
    words.removeEmptyStrings();
    for (int n = words.size(); n > 0; --n)
    {
        const auto name = FirmwareLibrary::normalise (words.joinIntoString ("", 0, n));
        if (name.length() < 3)
            break;
        const auto ref = nameRefs.find (juce::String (it.isRfm1() ? kRfm1NameKey : "") + name);
        if (ref == nameRefs.end())
            continue;
        FirmwareLibrary::Listing l;
        const auto id = ref->second.fromFirstOccurrenceOf (":", false, false);
        if (ref->second.startsWith ("list:"))
            l = listingOf (list[entryById.at (id)]);
        else
            l = listingOf (id, hubIndex.at (id));
        l.how = How::name;
        l.version = {};
        return l;
    }
    return {};
}

void CloudCatalog::describeLibrary()
{
    // with no list yet (none kept, none fetched), what the library was told before stands
    if (list.empty() && hubIndex.empty())
        return;
    library.describe ([this] (const FirmwareLibrary::Item& it) { return describe (it); });
}

void CloudCatalog::reindex()
{
    rebuildNames();
    // what the lists say of each file first: the index goes by it
    describeLibrary();
    byKey.clear();
    heldById.clear();
    using How = FirmwareLibrary::Listing::How;
    for (const auto& it : library.items())
    {
        if (it.cloudId.isNotEmpty())
        {
            byKey[it.cloudId] = it.file;
            heldById[it.cloudId.upToLastOccurrenceOf ("@", false, false)].push_back (
                { it.file, it.cloudId.fromLastOccurrenceOf ("@", false, false), true });
            continue;
        }
        if (! it.listing.ref.startsWith ("list:"))
            continue;
        const auto e = entryById.find (it.listing.ref.fromFirstOccurrenceOf (":", false, false));
        if (e == entryById.end())
            continue;
        const auto& entry = list[e->second];
        // put in the folder some other way, byte for byte the package the list has now: that is in it
        if (it.listing.how == How::checksum)
        {
            byKey.emplace (entry.key(), it.file);
            heldById[entry.id].push_back ({ it.file, it.listing.version, true });
        }
        // one named for it (a release its list no longer links): its own name, not one made from it
        else if (it.listing.how == How::name)
        {
            const auto own = FirmwareLibrary::normalise (it.ownName().first);
            if (own.isNotEmpty() && (own == FirmwareLibrary::normalise (entry.name) || own == FirmwareLibrary::normalise (entry.id)))
                heldById[entry.id].push_back ({ it.file, it.version(), false });
        }
    }
}

juce::String CloudCatalog::comparableVersion (const Entry& e)
{
    if (e.version.containsAnyOf ("0123456789"))
        return e.version;
    const auto file = e.package.upToFirstOccurrenceOf ("?", false, false).fromLastOccurrenceOf ("/", false, false);
    return FirmwareLibrary::splitVersion (juce::URL::removeEscapeChars (file).upToLastOccurrenceOf (".", false, false)).second;
}

const CloudCatalog::Held* CloudCatalog::heldCurrent (const Entry& e) const
{
    const auto at = heldById.find (e.id);
    if (at == heldById.end())
        return nullptr;
    const auto want = comparableVersion (e);
    const Held* best = nullptr;
    for (const auto& h : at->second)
    {
        if (! h.file.existsAsFile())
            continue;
        const auto c = FirmwareLibrary::compareVersions (h.version, want);
        // a download of another version that cannot be told apart from it is not it
        const bool current = c.has_value() ? *c >= 0 : ! h.exact;
        if (current && (best == nullptr || FirmwareLibrary::compareVersions (h.version, best->version).value_or (0) > 0))
            best = &h;
    }
    return best;
}

CloudCatalog::Status CloudCatalog::statusOf (const Entry& e) const
{
    if (downloading.count (e.key()) != 0)
        return Status::downloading;
    if (const auto it = byKey.find (e.key()); it != byKey.end() && it->second.existsAsFile())
        return Status::inLibrary;
    if (heldCurrent (e) != nullptr)
        return Status::inLibrary;
    if (! e.downloadable())
        return Status::installerOnly;
    if (failures.count (e.key()) != 0)
        return Status::failed;
    if (const auto at = heldById.find (e.id); at != heldById.end()
        && std::any_of (at->second.begin(), at->second.end(), [] (const Held& h) { return h.file.existsAsFile(); }))
        return Status::update;
    return Status::get;
}

juce::String CloudCatalog::failureOf (const Entry& e) const
{
    if (const auto it = failures.find (e.key()); it != failures.end())
        return it->second;
    if (const auto p = persistedFailures.find (e.key()); p != persistedFailures.end())
        return p->second.message;
    return {};
}

juce::File CloudCatalog::fileOf (const Entry& e) const
{
    if (const auto it = byKey.find (e.key()); it != byKey.end() && it->second.existsAsFile())
        return it->second;
    if (const auto* h = heldCurrent (e))
        return h->file;
    return {};
}

juce::File CloudCatalog::downloadFolder() const
{
    const auto root = library.getRoot();
    if (root == juce::File() || library.isRootMissing())
        return {};
    return root.getChildFile (kFolderName);
}

void CloudCatalog::download (const Entry& e, Done then)
{
    auto fail = [&] (const juce::String& why)
    {
        rememberFailure (e, why);
        savePersistedFailures();
        sendChangeMessage();
        if (then != nullptr)
            then ({}, why);
    };
    if (! e.downloadable())
        return fail ("There is no package to download: it installs from its own page");
    if (const auto it = downloading.find (e.key()); it != downloading.end())
    {
        it->second.push_back (std::move (then));
        return;
    }

    if (library.getRoot() == juce::File())
    {
        const auto root = FirmwareLibrary::defaultRoot();
        root.createDirectory();
        library.setRoot (root);
    }
    const auto folder = downloadFolder();
    if (folder == juce::File())
        return fail ("The library's folder is not there: " + library.getRoot().getFullPathName());
    if (! folder.createDirectory())
        return fail ("Could not make the folder " + folder.getFullPathName());

    clearFailure (e.key());
    savePersistedFailures();
    downloading[e.key()].push_back (std::move (then));
    ++inFlight;
    sendChangeMessage();

    pool.addJob ([this, e, folder]
    {
        Got got;
        auto error = fetchPackage (e, got);
        auto as = e;
        if (got.version.isNotEmpty())
            as.version = got.version;
        const auto target = folder.getChildFile (as.fileName());
        if (error.isEmpty() && got.sha256.length() >= 32
            && ! packageDigest (got.bytes).equalsIgnoreCase (got.sha256.substring (0, 32)))
            error = "What " + hostOf (juce::URL (got.url)) + " sent is not the package its list names (its checksum differs)";
        if (error.isEmpty())
        {
            juce::TemporaryFile tmp (target);
            if (! tmp.getFile().replaceWithData (got.bytes.getData(), got.bytes.getSize()) || ! tmp.overwriteTargetFileWithTemporary())
                error = "Could not write " + target.getFullPathName();
        }
        post ([this, e, target, version = got.version, url = got.url, sha = got.sha256, error]
        {
            finished (e, target, version, url, sha, error);
        });
    });
}

void CloudCatalog::finished (const Entry& e, const juce::File& file, const juce::String& version, const juce::String& url,
                             const juce::String& sha256, const juce::String& error)
{
    --inFlight;
    auto waiting = std::move (downloading[e.key()]);
    downloading.erase (e.key());
    auto key = e.key();
    if (error.isEmpty() && version.isNotEmpty() && version != e.version)
    {
        // the Hub's newer one came: the entry is that version now
        for (auto& x : list)
            if (x.key() == e.key())
            {
                x.version = version;
                x.package = url;
                x.sha256 = sha256;
                key = x.key();
            }
        if (e.hub.isNotEmpty() && ! hubSource.isEmpty())
        {
            auto& p = hubIndex[e.hub];
            p.url = url;
            p.version = version;
            p.sha256 = sha256;
            keepHub();
        }
    }
    if (error.isEmpty())
    {
        clearFailure (key);
        library.adopt (file, key, e.repo);
    }
    else
    {
        if (const auto* row = find (key); row != nullptr)
            rememberFailure (*row, error);
        else
        {
            // the Hub may have moved this row to a new id@version key
            failures[key] = error;
            persistedDirty = true;
        }
    }
    savePersistedFailures();
    reindex();
    sendChangeMessage();
    for (auto& then : waiting)
        if (then != nullptr)
            then (error.isEmpty() ? file : juce::File(), error);
}
} // namespace fm1c
