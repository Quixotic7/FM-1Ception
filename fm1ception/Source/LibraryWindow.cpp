#include "LibraryWindow.h"
#include "Theme.h"
#include "fm1ception_engine.h"

namespace fm1c
{
namespace
{
using Item = FirmwareLibrary::Item;
using Category = FirmwareLibrary::Category;

const juce::Colour rowA { 0xff1c1d20 }, rowB { 0xff202124 };

/** What it is: a .fwsc, an .rfm1 or a Fantasy CFW. */
juce::String formatOf (const Item& it)
{
    return it.isFantasy() ? "Fantasy CFW" : it.isRfm1() ? "RFM1 native" : it.file.hasFileExtension ("rfm1") ? ".rfm1" : ".fwsc";
}

/** An .rfm1's manifest, as fm1e_rfm1_manifest reads it (kept by its digest: a file is read once). */
juce::var manifestOf (const Item& it)
{
    static std::map<juce::String, juce::var> kept;
    if (! it.isRfm1())
        return {};
    if (const auto k = kept.find (it.digest); k != kept.end())
        return k->second;
    juce::MemoryBlock bytes;
    juce::var v;
    if (it.file.loadFileAsData (bytes))
    {
        std::vector<uint8_t> json (1 << 16);
        auto n = fm1e_rfm1_manifest ((const uint8_t*) bytes.getData(), bytes.getSize(), json.data(), json.size());
        if (n > (int64_t) json.size())
        {
            json.resize ((size_t) n);
            n = fm1e_rfm1_manifest ((const uint8_t*) bytes.getData(), bytes.getSize(), json.data(), json.size());
        }
        if (n > 0)
            v = juce::JSON::parse (juce::String::fromUTF8 ((const char*) json.data(), (int) n));
    }
    if (kept.size() > 64)
        kept.clear();
    kept[it.digest] = v;
    return v;
}
constexpr float kStar = 13.0f, kStarGap = 1.5f, kStarsX = 6.0f;

/** The tiles' sort menu: a column of the table's, and which way. */
struct TileSort
{
    const char* name;
    LibraryView::Column column;
    bool forwards;
};
const TileSort kTileSorts[] {
    { "Name", LibraryView::firmwareName, true },
    { "Recently added", LibraryView::dateAdded, false },
    { "Recently updated", LibraryView::dateUpdated, false },
    { "Rating", LibraryView::rating, false },
    { "Most launched", LibraryView::launches, false },
    { "Category", LibraryView::category, true },
    { "Author", LibraryView::author, true },
    { "File name", LibraryView::fileName, true },
};

juce::Path pencilIcon (juce::Rectangle<float> r)
{
    const auto s = juce::jmin (r.getWidth(), r.getHeight());
    const auto b = juce::Rectangle<float> (s, s).withCentre (r.getCentre());
    auto at = [&b] (float x, float y) { return juce::Point<float> (b.getX() + x * b.getWidth(), b.getY() + y * b.getHeight()); };
    juce::Path p;
    p.startNewSubPath (at (0.08f, 0.92f));
    p.lineTo (at (0.14f, 0.66f));
    p.lineTo (at (0.70f, 0.10f));
    p.lineTo (at (0.90f, 0.30f));
    p.lineTo (at (0.34f, 0.86f));
    p.closeSubPath();
    p.startNewSubPath (at (0.14f, 0.66f));
    p.lineTo (at (0.34f, 0.86f));
    p.startNewSubPath (at (0.58f, 0.22f));
    p.lineTo (at (0.78f, 0.42f));
    return p;
}

juce::Path linkIconPath (juce::Rectangle<float> r)
{
    const auto s = juce::jmin (r.getWidth(), r.getHeight());
    const auto b = juce::Rectangle<float> (s, s).withCentre (r.getCentre());
    auto at = [&b] (float x, float y) { return juce::Point<float> (b.getX() + x * b.getWidth(), b.getY() + y * b.getHeight()); };
    juce::Path p;
    p.startNewSubPath (at (0.45f, 0.18f));
    p.lineTo (at (0.12f, 0.18f));
    p.lineTo (at (0.12f, 0.88f));
    p.lineTo (at (0.82f, 0.88f));
    p.lineTo (at (0.82f, 0.55f));
    p.startNewSubPath (at (0.45f, 0.55f));
    p.lineTo (at (0.92f, 0.08f));
    p.startNewSubPath (at (0.60f, 0.08f));
    p.lineTo (at (0.92f, 0.08f));
    p.lineTo (at (0.92f, 0.40f));
    return p;
}

juce::Path globeIconPath (juce::Rectangle<float> r)
{
    const auto s = juce::jmin (r.getWidth(), r.getHeight());
    const auto b = juce::Rectangle<float> (s, s).withCentre (r.getCentre());
    juce::Path p;
    p.addEllipse (b);
    p.addEllipse (b.reduced (s * 0.28f, 0.0f));
    p.startNewSubPath (b.getX(), b.getCentreY());
    p.lineTo (b.getRight(), b.getCentreY());
    // the parallels a quarter up and down, where they meet the circle
    for (const float y : { b.getCentreY() - s * 0.25f, b.getCentreY() + s * 0.25f })
    {
        p.startNewSubPath (b.getX() + s * 0.067f, y);
        p.lineTo (b.getRight() - s * 0.067f, y);
    }
    return p;
}

juce::String normalisedUrl (const juce::String& text)
{
    const auto s = text.trim();
    if (s.isEmpty() || s.contains ("://"))
        return s;
    return "https://" + s;
}

juce::String shortPathText (const juce::File& f)
{
    auto path = f.getFullPathName();
   #if JUCE_MAC || JUCE_LINUX
    const auto home = juce::File::getSpecialLocation (juce::File::userHomeDirectory).getFullPathName();
    if (path.startsWith (home + "/"))
        path = "~" + path.substring (home.length());
   #endif
    return path;
}

juce::String revealMenuText()
{
   #if JUCE_MAC
    return "Reveal in Finder";
   #elif JUCE_WINDOWS
    return "Show in Explorer";
   #else
    return "Show in File Manager";
   #endif
}
} // namespace

//==============================================================================
/** RATING: ten stars, lit up to the rating; the hovered one shows what a click sets. */
class LibraryView::Stars : public juce::Component
{
public:
    explicit Stars (LibraryView& o) : owner (o) {}

    void update (int r, const juce::File& f, int stars)
    {
        row = r;
        file = f;
        if (stars != value)
        {
            value = stars;
            repaint();
        }
    }

    void paint (juce::Graphics& g) override
    {
        const int shown = hot >= 0 ? hot + 1 : value;
        for (int i = 0; i < FirmwareLibrary::kMaxRating; ++i)
        {
            const auto box = star (i);
            juce::Path p;
            p.addStar (box.getCentre(), 5, kStar * 0.22f, kStar * 0.5f);
            if (i < shown)
                g.setColour (hot >= 0 ? theme::amber.withAlpha (i < value ? 1.0f : 0.6f) : theme::amber);
            else
                g.setColour (hot >= 0 && i < value ? theme::amber.withAlpha (0.25f) : theme::tray.brighter (0.35f));
            g.fillPath (p);
        }
    }

    void mouseMove (const juce::MouseEvent& e) override { setHot (starAt (e.position.x)); }
    void mouseExit (const juce::MouseEvent&) override { setHot (-1); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (e.mods.isPopupMenu())
        {
            owner.selectForMenu (row);
            owner.showRowMenu (row);
            return;
        }
        const int k = starAt (e.position.x);
        if (k < 0)
        {
            owner.table.selectRowsBasedOnModifierKeys (row, e.mods, false);
            return;
        }
        owner.library.setRating (file, k + 1 == value ? 0 : k + 1);
    }

private:
    juce::Rectangle<float> star (int i) const
    {
        return { kStarsX + (float) i * (kStar + kStarGap), ((float) getHeight() - kStar) * 0.5f, kStar, kStar };
    }

    int starAt (float x) const
    {
        const int i = (int) std::floor ((x - kStarsX + kStarGap * 0.5f) / (kStar + kStarGap));
        return juce::isPositiveAndBelow (i, FirmwareLibrary::kMaxRating) ? i : -1;
    }

    void setHot (int h)
    {
        if (h != hot)
        {
            hot = h;
            repaint();
        }
    }

    LibraryView& owner;
    int row = 0, value = 0, hot = -1;
    juce::File file;
};

//==============================================================================
/** SOURCE URL: a globe that opens it and a pencil to edit it, side by side in the middle; just the
    pencil while it has none. */
class LibraryView::Link : public juce::Component,
                          public juce::SettableTooltipClient
{
public:
    explicit Link (LibraryView& o) : owner (o) {}

    void update (int r, const juce::File& f, const juce::String& u)
    {
        row = r;
        file = f;
        if (u != url)
        {
            url = u;
            repaint();
        }
        setTooltip (url.isEmpty() ? juce::String ("Add where this firmware comes from") : url);
    }

    void beginEdit()
    {
        auto& view = owner;
        juce::CallOutBox::launchAsynchronously (std::make_unique<UrlEditor> (view.library, file, url),
                                                view.getLocalArea (this, getLocalBounds()), &view);
    }

    void paint (juce::Graphics& g) override
    {
        if (url.isNotEmpty())
        {
            const bool openable = openableUrl (url).isNotEmpty();
            g.setColour (! openable ? theme::dimSilk.withAlpha (0.5f) : hot == 1 ? theme::amber : theme::silk);
            g.strokePath (globeIcon (globeBox().reduced (5.0f)), juce::PathStrokeType (1.2f));
        }
        g.setColour (hot == 2 ? theme::amber : theme::dimSilk);
        g.strokePath (pencilIcon (pencilBox().reduced (5.5f)), juce::PathStrokeType (1.2f));
    }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const int h = pencilBox().contains (e.position) ? 2
                    : url.isNotEmpty() && openableUrl (url).isNotEmpty() && globeBox().contains (e.position) ? 1 : 0;
        if (h != hot)
        {
            hot = h;
            setMouseCursor (h != 0 ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
            repaint();
        }
    }

    void mouseExit (const juce::MouseEvent&) override
    {
        hot = 0;
        repaint();
    }

    void mouseDown (const juce::MouseEvent& e) override
    {
        if (e.mods.isPopupMenu())
        {
            owner.selectForMenu (row);
            owner.showRowMenu (row);
        }
        else if (pencilBox().contains (e.position))
        {
            beginEdit();
        }
        else if (url.isNotEmpty() && globeBox().contains (e.position))
        {
            if (const auto u = openableUrl (url); u.isNotEmpty())
                juce::URL (u).launchInDefaultBrowser();
        }
        else
        {
            owner.table.selectRowsBasedOnModifierKeys (row, e.mods, false);
        }
    }

private:
    /** The URL in a box of its own under the cell: Return or a click away keeps it, Escape does not. */
    class UrlEditor : public juce::TextEditor
    {
    public:
        UrlEditor (FirmwareLibrary& l, const juce::File& f, const juce::String& text) : library (l), file (f)
        {
            setFont (theme::font (12.5f));
            setTextToShowWhenEmpty ("https://...", theme::dimSilk);
            setIndents (6, 0);
            setJustification (juce::Justification::centredLeft);
            setText (text, false);
            setSize (420, 28);
            onReturnKey = [this] { close(); };
            onEscapeKey = [this]
            {
                keep = false;
                close();
            };
        }

        ~UrlEditor() override
        {
            if (keep)
                library.setUrl (file, normalisedUrl (getText()));
        }

        void parentHierarchyChanged() override
        {
            if (focused || getParentComponent() == nullptr)
                return;
            focused = true;
            juce::Component::SafePointer<UrlEditor> safe (this);
            juce::MessageManager::callAsync ([safe]
            {
                if (safe != nullptr && safe->isShowing())
                {
                    safe->grabKeyboardFocus();
                    safe->selectAll();
                }
            });
        }

    private:
        void close()
        {
            if (auto* box = findParentComponentOfClass<juce::CallOutBox>())
                box->dismiss();
        }

        FirmwareLibrary& library;
        const juce::File file;
        bool keep = true, focused = false;
    };

    static constexpr float kIcon = 24.0f;

    juce::Rectangle<float> globeBox() const
    {
        const auto c = getLocalBounds().toFloat().getCentre();
        return { c.x - kIcon, c.y - kIcon * 0.5f, kIcon, kIcon };
    }

    juce::Rectangle<float> pencilBox() const
    {
        const auto c = getLocalBounds().toFloat().getCentre();
        return { url.isEmpty() ? c.x - kIcon * 0.5f : c.x, c.y - kIcon * 0.5f, kIcon, kIcon };
    }

    LibraryView& owner;
    juce::File file;
    juce::String url;
    int row = 0, hot = 0;
};

//==============================================================================
/** FIRMWARE NAME while it is being edited. Return keeps it, Escape does not; an empty name goes
    back to the one the firmware gives itself. */
class LibraryView::NameEditor : public juce::TextEditor
{
public:
    NameEditor (LibraryView& o, const juce::File& f, const juce::String& text) : owner (o), file (f)
    {
        setFont (theme::font (12.5f));
        setText (text, false);
        onReturnKey = [this] { finish (true); };
        onEscapeKey = [this] { finish (false); };
        onFocusLost = [this] { finish (true); };
    }

    const juce::File& getFile() const { return file; }

    void parentHierarchyChanged() override
    {
        if (! focused && getParentComponent() != nullptr)
        {
            focused = true;
            juce::Component::SafePointer<NameEditor> safe (this);
            juce::MessageManager::callAsync ([safe]
            {
                if (safe != nullptr && safe->isShowing())
                {
                    safe->grabKeyboardFocus();
                    safe->selectAll();
                }
            });
        }
    }

private:
    void finish (bool keep)
    {
        if (done)
            return;
        done = true;
        auto& o = owner;
        o.editingName = juce::File();
        if (keep)
            o.library.setCustomName (file, getText());
        juce::Component::SafePointer<LibraryView> safe (&o);
        juce::MessageManager::callAsync ([safe]
        {
            if (safe != nullptr)
                safe->table.updateContent();
        });
    }

    LibraryView& owner;
    const juce::File file;
    bool focused = false, done = false;
};

//==============================================================================
/** The bar's view button: a grid of four, lit while the tiles are shown. */
class LibraryView::GridButton : public juce::Button
{
public:
    GridButton() : juce::Button ("Tiles") { setClickingTogglesState (true); }

    void paintButton (juce::Graphics& g, bool over, bool down) override
    {
        const auto b = getLocalBounds().toFloat().reduced (0.5f);
        const bool on = getToggleState();
        g.setColour (on ? theme::amber : over ? theme::tray.brighter (0.15f) : theme::tray);
        g.fillRoundedRectangle (b, 6.0f);
        g.setColour (on ? theme::header : over || down ? theme::silk : theme::dimSilk);
        const auto icon = b.withSizeKeepingCentre (14.0f, 14.0f);
        constexpr float s = 6.0f, gap = 2.0f;
        for (int y = 0; y < 2; ++y)
            for (int x = 0; x < 2; ++x)
                g.fillRoundedRectangle (icon.getX() + (float) x * (s + gap), icon.getY() + (float) y * (s + gap), s, s, 1.2f);
    }
};

//==============================================================================
/** The firmwares as tiles: each with its screen (else the Hub's card), its name large, its version
    and author, its category and stars. The selection is the table's, so the row menu, Delete,
    dragging to an engine and the info panel go on as they do for the table. The tiles on screen
    with no screens kept have them captured in the background. */
class LibraryView::Tiles : public juce::Component,
                           private juce::ChangeListener,
                           private juce::Timer
{
public:
    Tiles (LibraryView& o, ScreenCache* c) : owner (o), cache (c)
    {
        setWantsKeyboardFocus (true);
        if (cache != nullptr)
            cache->addChangeListener (this);
    }

    ~Tiles() override
    {
        if (cache != nullptr)
            cache->removeChangeListener (this);
    }

    /** Lays them out across `width`, as many rows of them as they take. */
    void update (int width)
    {
        const int inner = juce::jmax (kMinW, width - 2 * kPad);
        cols = juce::jmax (1, (inner + kGap) / (kMinW + kGap));
        tileW = (inner - (cols - 1) * kGap) / cols;
        tileH = tileW + kTextH;
        const int lines = (owner.numRows() + cols - 1) / cols;
        setSize (width, juce::jmax (1, 2 * kPad + lines * tileH + juce::jmax (0, lines - 1) * kGap));
        queuedFirst = queuedLast = -1;
        repaint();
        startTimer (150);
    }

    juce::Rectangle<int> tileBounds (int row) const
    {
        return { kPad + (row % cols) * (tileW + kGap), kPad + (row / cols) * (tileH + kGap), tileW, tileH };
    }

    int rowAt (juce::Point<int> p) const
    {
        if (p.x < kPad || p.y < kPad)
            return -1;
        const int c = (p.x - kPad) / (tileW + kGap), line = (p.y - kPad) / (tileH + kGap);
        const int row = line * cols + c;
        return c < cols && juce::isPositiveAndBelow (row, owner.numRows()) && tileBounds (row).contains (p) ? row : -1;
    }

    int rowUnderMouse() const
    {
        return isShowing() && isMouseOver (true) ? rowAt (getMouseXYRelative()) : -1;
    }

    void scrollTo (int row)
    {
        auto* vp = findParentComponentOfClass<juce::Viewport>();
        if (vp == nullptr || ! juce::isPositiveAndBelow (row, owner.numRows()))
            return;
        const auto b = tileBounds (row);
        const auto view = vp->getViewArea();
        if (b.getY() < view.getY())
            vp->setViewPosition (0, b.getY() - kPad);
        else if (b.getBottom() > view.getBottom())
            vp->setViewPosition (0, b.getBottom() + kPad - view.getHeight());
    }

    void paint (juce::Graphics& g) override
    {
        const auto [first, last] = rowsIn (g.getClipBounds());
        for (int row = first; row < last; ++row)
            paintTile (g, row);
        if (const auto shown = rowsIn (visibleArea()); shown.first != queuedFirst || shown.second != queuedLast)
            startTimer (200);
    }

    void mouseMove (const juce::MouseEvent& e) override
    {
        const int row = rowAt (e.getPosition());
        setHover (row, row >= 0 ? starAt (row, e.getPosition()) : -1);
    }

    void mouseExit (const juce::MouseEvent&) override { setHover (-1, -1); }

    void mouseDown (const juce::MouseEvent& e) override
    {
        grabKeyboardFocus();
        pressed = -1;
        dragged = selectOnUp = false;
        const int row = rowAt (e.getPosition());
        if (row < 0)
        {
            if (! e.mods.isPopupMenu())
                owner.table.deselectAllRows();
            repaint();
            return;
        }
        if (e.mods.isPopupMenu())
        {
            owner.selectForMenu (row);
            repaint();
            owner.showRowMenu (row);
            return;
        }
        if (const int k = starAt (row, e.getPosition()); k >= 0)
        {
            const auto& it = owner.itemAt (row);
            owner.library.setRating (it.file, k + 1 == it.rating ? 0 : k + 1);
            return;
        }
        pressed = row;
        // a click in the selection keeps it until the mouse comes up, so all of it can be dragged
        if (owner.table.isRowSelected (row) && ! e.mods.isCommandDown() && ! e.mods.isShiftDown())
            selectOnUp = true;
        else
            owner.table.selectRowsBasedOnModifierKeys (row, e.mods, false);
        repaint();
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (pressed < 0 || dragged || e.getDistanceFromDragStart() < 6)
            return;
        dragged = true;
        selectOnUp = false;
        const auto& it = owner.itemAt (pressed);
        auto img = pictureOf (it);
        if (img.isValid())
            img = img.rescaled (72, 72, juce::Graphics::mediumResamplingQuality);
        else
        {
            // (with no image the drag would show all of the tiles)
            img = juce::Image (juce::Image::ARGB, 72, 72, true);
            juce::Graphics g (img);
            g.setColour (theme::bezel);
            g.fillRoundedRectangle (img.getBounds().toFloat(), 5.0f);
            g.setColour (theme::silk);
            g.setFont (theme::font (11.0f, true));
            g.drawFittedText (it.name(), img.getBounds().reduced (6), juce::Justification::centred, 3);
        }
        owner.startDragging ("fm1c-library", this, juce::ScaledImage (img));
    }

    void mouseUp (const juce::MouseEvent&) override
    {
        if (selectOnUp && ! dragged && pressed >= 0)
            owner.table.selectRow (pressed);
        selectOnUp = false;
        pressed = -1;
        repaint();
    }

    void mouseDoubleClick (const juce::MouseEvent& e) override
    {
        if (const int row = rowAt (e.getPosition()); row >= 0 && starAt (row, e.getPosition()) < 0)
            owner.loadInto (owner.engines.selected(), owner.itemAt (row).file);
    }

    bool keyPressed (const juce::KeyPress& k) override
    {
        const int n = owner.numRows();
        if (n == 0)
            return false;
        const int now = owner.table.getLastRowSelected();
        int next;
        if (k == juce::KeyPress::leftKey)        next = now < 0 ? 0 : now - 1;
        else if (k == juce::KeyPress::rightKey)  next = now < 0 ? 0 : now + 1;
        else if (k == juce::KeyPress::upKey)     next = now < 0 ? 0 : now - cols;
        else if (k == juce::KeyPress::downKey)   next = now < 0 ? 0 : now + cols;
        else if (k == juce::KeyPress::homeKey)   next = 0;
        else if (k == juce::KeyPress::endKey)    next = n - 1;
        else if (k == juce::KeyPress::returnKey)
        {
            if (now >= 0)
                owner.loadInto (owner.engines.selected(), owner.itemAt (now).file);
            return true;
        }
        else if (k == juce::KeyPress::deleteKey || k == juce::KeyPress::backspaceKey)
        {
            owner.confirmTrash (owner.selectedFiles());
            return true;
        }
        else if (k == juce::KeyPress ('a', juce::ModifierKeys::commandModifier, 0))
        {
            owner.table.selectRangeOfRows (0, n - 1, true);
            repaint();
            return true;
        }
        else
            return false;
        next = juce::jlimit (0, n - 1, next);
        owner.table.selectRow (next);
        scrollTo (next);
        repaint();
        return true;
    }

private:
    static constexpr int kMinW = 176, kGap = 14, kPad = 16, kInset = 8;
    // below the screen: a gap, the name, its version and author, its category and stars
    static constexpr int kNameH = 21, kSubH = 17, kFootH = 20, kTextH = 8 + kNameH + kSubH + kFootH + 4;
    static constexpr float kStar = 11.0f, kStarGap = 1.5f;

    void changeListenerCallback (juce::ChangeBroadcaster*) override { repaint(); }

    void timerCallback() override
    {
        stopTimer();
        if (cache == nullptr || ! isShowing())
            return;
        std::tie (queuedFirst, queuedLast) = rowsIn (visibleArea());
        // the screens on screen first, then the line below
        std::vector<std::pair<juce::String, juce::File>> jobs;
        for (int row = queuedFirst; row < juce::jmin (owner.numRows(), queuedLast + cols); ++row)
            if (const auto& it = owner.itemAt (row); it.isPackage && it.digest.isNotEmpty())
                jobs.push_back ({ it.digest, it.file });
        cache->captureInBackground (std::move (jobs));
    }

    juce::Rectangle<int> visibleArea() const
    {
        if (auto* vp = findParentComponentOfClass<juce::Viewport>())
            return vp->getViewArea();
        return getLocalBounds();
    }

    /** The rows of the tiles `area` touches, first to one past the last. */
    std::pair<int, int> rowsIn (juce::Rectangle<int> area) const
    {
        const int pitch = tileH + kGap;
        if (pitch <= kGap)
            return { 0, 0 };
        const int first = juce::jmax (0, (area.getY() - kPad) / pitch) * cols;
        const int last = juce::jmin (owner.numRows(), (juce::jmax (0, area.getBottom() - kPad) / pitch + 1) * cols);
        return { juce::jmin (first, last), last };
    }

    juce::Rectangle<float> starBox (int row, int i) const
    {
        const auto b = tileBounds (row).reduced (kInset);
        const float right = (float) b.getRight(), y = (float) b.getBottom() - 4.0f - (float) kFootH * 0.5f - kStar * 0.5f;
        return { right - (float) (FirmwareLibrary::kMaxRating - i) * (kStar + kStarGap), y, kStar, kStar };
    }

    int starAt (int row, juce::Point<int> p) const
    {
        for (int i = 0; i < FirmwareLibrary::kMaxRating; ++i)
            if (starBox (row, i).expanded (kStarGap * 0.5f, 3.0f).contains (p.toFloat()))
                return i;
        return -1;
    }

    void setHover (int row, int star)
    {
        if (row == hovered && star == hotStar)
            return;
        if (hovered >= 0)
            repaint (tileBounds (hovered));
        hovered = row;
        hotStar = star;
        if (hovered >= 0)
            repaint (tileBounds (hovered));
    }

    juce::Image pictureOf (const FirmwareLibrary::Item& it) const
    {
        if (cache == nullptr)
            return {};
        if (it.isPackage && it.digest.isNotEmpty())
            if (auto img = cache->thumbOf (it.digest); img.isValid())
                return img;
        if (owner.cloud != nullptr)
            if (const auto url = owner.cloud->cardOf (it); url.isNotEmpty())
                return cache->cardOf (url);
        return {};
    }

    juce::String placeholderOf (const FirmwareLibrary::Item& it) const
    {
        if (! it.isPackage)
            return "Not an FM-1 update package";
        if (cache == nullptr || it.digest.isEmpty())
            return "No screen";
        if (cache->isQueued (it.digest))
            return "Booting it for its screen...";
        if (cache->hasFailed (it.digest))
            return "Its screen could not be captured";
        return "Its screen comes in a moment";
    }

    void paintTile (juce::Graphics& g, int row)
    {
        const auto& it = owner.itemAt (row);
        const auto r = tileBounds (row);
        const bool selected = owner.table.isRowSelected (row), hot = row == hovered;

        g.setColour (selected ? theme::amber.withAlpha (0.14f) : hot ? rowB.brighter (0.07f) : rowB);
        g.fillRoundedRectangle (r.toFloat(), 8.0f);
        g.setColour (selected ? theme::amber.withAlpha (0.9f) : hot ? theme::tray.brighter (0.35f) : theme::tray);
        g.drawRoundedRectangle (r.toFloat().reduced (selected ? 1.0f : 0.5f), 8.0f, selected ? 2.0f : 1.0f);

        auto area = r.reduced (kInset);
        const auto screen = area.removeFromTop (area.getWidth());
        g.setColour (theme::bezel);
        g.fillRoundedRectangle (screen.toFloat(), 5.0f);
        const auto inner = screen.reduced (4);
        if (const auto img = pictureOf (it); img.isValid())
        {
            g.setImageResamplingQuality (juce::Graphics::mediumResamplingQuality);
            g.drawImage (img, juce::RectanglePlacement (juce::RectanglePlacement::centred).appliedTo (img.getBounds().toFloat(), inner.toFloat()));
        }
        else
        {
            g.setColour (it.isPackage ? theme::dimSilk.withAlpha (0.8f) : theme::warn.withAlpha (0.8f));
            g.setFont (theme::font (11.5f));
            g.drawFittedText (placeholderOf (it), inner.reduced (12), juce::Justification::centred, 3);
        }

        area.removeFromTop (8);
        const auto nameFont = theme::font (15.5f, true);
        auto line = area.removeFromTop (kNameH);
        const auto name = it.name();
        g.setFont (nameFont);
        g.setColour (! it.isPackage ? theme::warn : selected ? juce::Colours::white : theme::silk);
        g.drawText (name, line, juce::Justification::centredLeft, true);
        if (const float w = juce::GlyphArrangement::getStringWidth (nameFont, name); isBase (it) && w < (float) line.getWidth() - 30.0f)
        {
            g.setFont (theme::font (13.0f));
            g.setColour (theme::dimSilk);
            g.drawText (FirmwareLibrary::kBaseMark, line.withTrimmedLeft ((int) std::ceil (w)), juce::Justification::centredLeft, true);
        }

        line = area.removeFromTop (kSubH);
        juce::String sub = it.version();
        if (it.listing.author.isNotEmpty())
            sub << (sub.isNotEmpty() ? juce::String (juce::CharPointer_UTF8 ("  \xc2\xb7  ")) : juce::String()) << it.listing.author;
        g.setFont (theme::font (12.5f));
        g.setColour (theme::dimSilk);
        g.drawText (sub.isNotEmpty() ? sub : it.file.getFileName(), line, juce::Justification::centredLeft, true);

        line = area.removeFromTop (kFootH);
        const int shown = hot && hotStar >= 0 ? hotStar + 1 : it.rating;
        for (int i = 0; i < FirmwareLibrary::kMaxRating; ++i)
        {
            const auto box = starBox (row, i);
            juce::Path p;
            p.addStar (box.getCentre(), 5, kStar * 0.22f, kStar * 0.5f);
            if (i < shown)
                g.setColour (hot && hotStar >= 0 ? theme::amber.withAlpha (i < it.rating ? 1.0f : 0.6f) : theme::amber);
            else
                g.setColour (hot ? theme::tray.brighter (0.5f) : theme::tray.brighter (0.3f));
            g.fillPath (p);
        }
        const auto cat = it.shownCategory();
        juce::String kind = cat == Category::none ? juce::String() : FirmwareLibrary::categoryName (cat);
        if (it.subcategory.isNotEmpty())
            kind << juce::String (juce::CharPointer_UTF8 (" \xc2\xb7 ")) << it.subcategory;
        g.setFont (theme::font (11.5f));
        g.setColour (theme::silk.withAlpha (0.65f));
        g.drawText (kind, line.withTrimmedRight ((int) ((float) FirmwareLibrary::kMaxRating * (kStar + kStarGap)) + 6),
                    juce::Justification::centredLeft, true);
    }

    LibraryView& owner;
    ScreenCache* const cache;
    int cols = 1, tileW = kMinW, tileH = kMinW + kTextH;
    int hovered = -1, hotStar = -1, pressed = -1, queuedFirst = -1, queuedLast = -1;
    bool dragged = false, selectOnUp = false;
};

//==============================================================================
LibraryView::LibraryView (FirmwareLibrary& lib, Engines e, CloudCatalog* c, ScreenCache* s)
    : library (lib), engines (std::move (e)), cloud (c), info (s)
{
    lnf.setColourScheme (juce::LookAndFeel_V4::getMidnightColourScheme());
    lnf.setColour (juce::PopupMenu::backgroundColourId, theme::header);
    lnf.setColour (juce::PopupMenu::textColourId, theme::silk);
    lnf.setColour (juce::PopupMenu::headerTextColourId, theme::amber);
    lnf.setColour (juce::PopupMenu::highlightedBackgroundColourId, theme::amber.withAlpha (0.85f));
    lnf.setColour (juce::PopupMenu::highlightedTextColourId, theme::header);
    lnf.setColour (juce::TooltipWindow::backgroundColourId, theme::header);
    lnf.setColour (juce::TooltipWindow::textColourId, theme::silk);
    lnf.setColour (juce::TooltipWindow::outlineColourId, theme::tray);
    lnf.setColour (juce::TextButton::buttonColourId, theme::tray);
    lnf.setColour (juce::TextButton::buttonOnColourId, theme::amber);
    lnf.setColour (juce::TextButton::textColourOffId, theme::silk);
    lnf.setColour (juce::TextButton::textColourOnId, theme::header);
    lnf.setColour (juce::ComboBox::outlineColourId, theme::tray);
    lnf.setColour (juce::TextEditor::backgroundColourId, theme::header);
    lnf.setColour (juce::TextEditor::textColourId, theme::silk);
    lnf.setColour (juce::TextEditor::outlineColourId, theme::tray.brighter (0.2f));
    lnf.setColour (juce::TextEditor::focusedOutlineColourId, theme::amber);
    lnf.setColour (juce::TextEditor::highlightColourId, theme::amber.withAlpha (0.35f));
    lnf.setColour (juce::CaretComponent::caretColourId, theme::amber);
    lnf.setColour (juce::ListBox::backgroundColourId, rowA);
    lnf.setColour (juce::ListBox::outlineColourId, juce::Colours::black);
    lnf.setColour (juce::TableHeaderComponent::backgroundColourId, theme::header);
    lnf.setColour (juce::TableHeaderComponent::textColourId, theme::dimSilk);
    lnf.setColour (juce::TableHeaderComponent::outlineColourId, theme::tray);
    lnf.setColour (juce::TableHeaderComponent::highlightColourId, theme::tray);
    lnf.setColour (juce::ScrollBar::thumbColourId, theme::dimSilk.withAlpha (0.6f));
    lnf.setColour (juce::AlertWindow::backgroundColourId, theme::header);
    lnf.setColour (juce::AlertWindow::textColourId, theme::silk);
    lnf.setColour (juce::AlertWindow::outlineColourId, theme::tray);
    setLookAndFeel (&lnf);

    pathButton.onClick = [this] { choosePath(); };
    addAndMakeVisible (pathButton);
    rescanButton.setTooltip ("Look through the folder again");
    rescanButton.onClick = [this] { library.rescan(); };
    addAndMakeVisible (rescanButton);
    cleanButton.onClick = [this] { confirmCleanUp(); };
    addAndMakeVisible (cleanButton);
    refreshButton.setTooltip ("Fetch the lists of firmwares again: mutant.cloud's and RemoteFM1's");
    refreshButton.onClick = [this] { if (cloud != nullptr) cloud->refresh(); };
    addChildComponent (refreshButton);

    localTab.setTooltip ("The firmwares in your folder");
    cloudTab.setTooltip ("Community firmwares (.fwsc) from mutant.cloud's list, to download into your folder");
    cloudRfm1Tab.setTooltip ("Native firmwares (.rfm1) from RemoteFM1's catalog, to download into your folder");
    localTab.setConnectedEdges (juce::Button::ConnectedOnRight);
    cloudTab.setConnectedEdges (juce::Button::ConnectedOnLeft | juce::Button::ConnectedOnRight);
    cloudRfm1Tab.setConnectedEdges (juce::Button::ConnectedOnLeft);
    localTab.onClick = [this] { showTab (Tab::local); };
    cloudTab.onClick = [this] { showTab (Tab::cloud); };
    cloudRfm1Tab.onClick = [this] { showTab (Tab::cloudRfm1); };
    addAndMakeVisible (localTab);
    addAndMakeVisible (cloudTab);
    addAndMakeVisible (cloudRfm1Tab);
    infoButton.setTooltip ("The panel at the right: the firmware under the mouse, else the one selected, with its screens");
    infoButton.setClickingTogglesState (true);
    infoButton.setToggleState (library.isInfoShown(), juce::dontSendNotification);
    infoButton.onClick = [this] { showInfo (infoButton.getToggleState()); };
    addAndMakeVisible (infoButton);
    addChildComponent (info);
    localTab.setVisible (cloud != nullptr);
    cloudTab.setVisible (cloud != nullptr);

    search.setTextToShowWhenEmpty ("Search names", theme::dimSilk);
    search.setFont (theme::font (13.0f));
    search.setIndents (8, 0);
    search.setJustification (juce::Justification::centredLeft);
    search.onTextChange = [this]
    {
        refill();
        if (cloudTable != nullptr)
            cloudTable->setSearch (search.getText());
    };
    search.onEscapeKey = [this]
    {
        search.clear();
        search.onTextChange();
    };
    addAndMakeVisible (search);

    tilesButton = std::make_unique<GridButton>();
    tilesButton->setTooltip ("Expanded view: each firmware as a tile, with its screen and its name large (again for the table)");
    tilesButton->setToggleState (library.areTilesShown(), juce::dontSendNotification);
    tilesButton->onClick = [this] { showTiles (tilesButton->getToggleState()); };
    addAndMakeVisible (*tilesButton);
    tiles = std::make_unique<Tiles> (*this, s);
    tileViewport.setViewedComponent (tiles.get(), false);
    tileViewport.setScrollBarsShown (true, false);
    tileViewport.setScrollBarThickness (11);
    addChildComponent (tileViewport);
    for (int i = 0; i < (int) std::size (kTileSorts); ++i)
        sortBox.addItem ("Sort: " + juce::String (kTileSorts[i].name), i + 1);
    sortBox.setTooltip ("How the tiles are sorted (the table's columns sort it too)");
    sortBox.onChange = [this]
    {
        if (const int i = sortBox.getSelectedId() - 1; juce::isPositiveAndBelow (i, (int) std::size (kTileSorts)))
            sortBy (kTileSorts[i].column, kTileSorts[i].forwards);
    };
    addChildComponent (sortBox);

    auto& h = table.getHeader();
    const int flags = juce::TableHeaderComponent::defaultFlags;
    h.addColumn ("FILE NAME", fileName, 210, 90, 2000, flags);
    h.addColumn ("FIRMWARE NAME", firmwareName, 190, 90, 2000, flags);
    h.addColumn ("VERSION", version, 80, 50, 300, flags);
    h.addColumn ("FORMAT", format, 96, 60, 300, flags);
    h.addColumn ("AUTHOR", author, 130, 60, 600, flags);
    h.addColumn ("BUILT ON", builtOn, 110, 60, 400, flags);
    h.addColumn ("DESCRIPTION", description, 260, 90, 3000, flags);
    h.addColumn ("DATE ADDED", dateAdded, 106, 80, 400, flags);
    h.addColumn ("DATE UPDATED", dateUpdated, 116, 80, 400, flags);
    h.addColumn ("CATEGORY", category, 104, 80, 300, flags);
    h.addColumn ("SUB CATEGORY", subcategory, 124, 80, 300, flags);
    const int starsW = (int) std::ceil (kStarsX * 2.0f + (float) FirmwareLibrary::kMaxRating * (kStar + kStarGap));
    h.addColumn ("RATING", rating, starsW, starsW, starsW + 40, flags);
    h.addColumn ("LAUNCHES", launches, 90, 60, 200, flags);
    h.addColumn ("SOURCE URL", sourceUrl, kSourceW, kSourceW, kSourceW + 60, flags);
    h.setSortColumnId (fileName, true);
    h.setStretchToFitActive (false);
    if (const auto saved = library.getColumns(); saved.isNotEmpty())
    {
        h.restoreFromString (saved);
        // (a column the saved layout does not know goes last: these go beside the one they follow)
        for (const auto [column, after] : { std::pair (subcategory, category), std::pair (builtOn, author), std::pair (launches, rating), std::pair (format, version) })
            if (! saved.contains ("id=\"" + juce::String ((int) column) + "\""))
                h.moveColumn (column, h.getIndexOfColumnId (after, false) + 1);
    }
    // (a width saved is taken as it was, past the column's limits)
    if (h.getColumnWidth (rating) > starsW + 40)
        h.setColumnWidth (rating, starsW);
    if (h.getColumnWidth (sourceUrl) > kSourceW + 60)
        h.setColumnWidth (sourceUrl, kSourceW);
    sortColumn = h.getSortColumnId() != 0 ? h.getSortColumnId() : (int) fileName;
    sortForwards = h.isSortedForwards();

    table.setRowHeight (24);
    table.setHeaderHeight (26);
    table.setMultipleSelectionEnabled (true);
    table.setOutlineThickness (0);
    table.getViewport()->setScrollBarThickness (11);
    addAndMakeVisible (table);

    note.setFont (theme::font (14.0f));
    note.setColour (juce::Label::textColourId, theme::dimSilk);
    note.setJustificationType (juce::Justification::centred);
    note.setInterceptsMouseClicks (false, false);
    addChildComponent (note);

    library.addChangeListener (this);
    if (cloud != nullptr)
        cloud->addChangeListener (this);
    refill();
    showTab (cloud == nullptr || ! library.isCloudShown() ? Tab::local : library.isRfm1Shown() ? Tab::cloudRfm1 : Tab::cloud);
    startTimer (80);
}

LibraryView::~LibraryView()
{
    stopTimer();
    saveColumns();
    tileViewport.setViewedComponent (nullptr, false);
    library.removeChangeListener (this);
    if (cloud != nullptr)
        cloud->removeChangeListener (this);
    cloudTable.reset();
    setLookAndFeel (nullptr);
}

void LibraryView::saveColumns()
{
    library.setColumns (table.getHeader().toString());
    if (cloudTable != nullptr)
        cloudTable->saveColumns();
}

void LibraryView::refreshFromLibrary()
{
    refill();
    library.rescan();
    if (isCloudShown())
        cloud->refreshOnce();
}

void LibraryView::showTab (Tab tab)
{
    const bool on = tab != Tab::local && cloud != nullptr;
    const bool rfm1 = on && tab == Tab::cloudRfm1;
    if (on && cloudTable == nullptr)
    {
        cloudTable = std::make_unique<CloudView> (*cloud, library, engines);
        cloudTable->setRfm1 (rfm1);
        cloudTable->setSearch (search.getText());
        addChildComponent (*cloudTable);
    }
    if (on)
        cloudTable->setRfm1 (rfm1);
    if (cloudTable != nullptr)
        cloudTable->setVisible (on);
    table.setVisible (! on && ! areTilesShown());
    tileViewport.setVisible (! on && areTilesShown());
    tilesButton->setVisible (! on);
    pathButton.setVisible (! on);
    rescanButton.setVisible (! on);
    cleanButton.setVisible (! on);
    refreshButton.setVisible (on);
    refreshButton.setEnabled (cloud != nullptr && ! cloud->isFetching());
    localTab.setToggleState (! on, juce::dontSendNotification);
    cloudTab.setToggleState (on && ! rfm1, juce::dontSendNotification);
    cloudRfm1Tab.setToggleState (rfm1, juce::dontSendNotification);
    search.setTextToShowWhenEmpty (on ? "Search names, authors, about" : "Search names", theme::dimSilk);
    if (cloud != nullptr)
    {
        library.setCloudShown (on);
        if (on)
            library.setRfm1Shown (rfm1);
    }
    overSource = false;
    setMouseCursor (juce::MouseCursor::NormalCursor);
    if (on)
        cloud->refreshOnce();
    infoStale = true;
    resized();
    updateStatus();
    updateInfo();
}

bool LibraryView::areTilesShown() const
{
    return library.areTilesShown();
}

void LibraryView::showTiles (bool on)
{
    library.setTilesShown (on);
    tilesButton->setToggleState (on, juce::dontSendNotification);
    const bool local = ! isCloudShown();
    table.setVisible (local && ! on);
    tileViewport.setVisible (local && on);
    infoStale = true;
    syncSortBox();
    resized();
    if (on && local)
        tiles->scrollTo (table.getLastRowSelected());
    else if (local)
        table.scrollToEnsureRowIsOnscreen (juce::jmax (0, table.getLastRowSelected()));
    repaint();
}

void LibraryView::setFilters (const std::set<Category>& categories, bool rated, bool recent)
{
    categoryFilter = categories;
    ratedOnly = rated;
    newOnly = recent;
    refill();
    repaint (filterArea);
}

void LibraryView::showInfo (bool on)
{
    library.setInfoShown (on);
    infoButton.setToggleState (on, juce::dontSendNotification);
    infoStale = true;
    resized();
    repaint();
    updateInfo();
}

int LibraryView::rowUnderMouse (const juce::TableListBox& t)
{
    if (! t.isShowing() || ! t.isMouseOver (true))
        return -1;
    const auto p = t.getMouseXYRelative();
    if (p.y < t.getHeaderHeight() || p.x >= t.getViewport()->getMaximumVisibleWidth())
        return -1;
    return t.getRowContainingPosition (p.x, p.y);
}

void LibraryView::updateInfo()
{
    if (! info.isVisible())
        return;
    InfoPanel::Info next;
    if (isCloudShown())
    {
        const int r = cloudTable->rowForInfo();
        if (r >= 0)
            next = infoOf (cloudTable->entryAt (r));
        else
            next.placeholder = "Point at a firmware, or select one, to see it here";
    }
    else
    {
        int r = areTilesShown() ? tiles->rowUnderMouse() : rowUnderMouse (table);
        if (r < 0)
            r = table.getLastRowSelected();
        if (juce::isPositiveAndBelow (r, numRows()))
            next = infoOf (itemAt (r));
        else
            next.placeholder = numRows() > 0 ? "Point at a firmware, or select one, to see it here" : juce::String();
    }
    if (next.key == infoKey && ! infoStale)
        return;
    infoKey = next.key;
    infoStale = false;
    info.show (std::move (next));
}

bool LibraryView::isBase (const Item& it)
{
    return it.listing.isBase && it.listing.exact();
}

void LibraryView::addListed (InfoPanel::Info& i, const juce::StringArray& tags, const juce::String& base,
                             const FirmwareFacts::Facts* source)
{
    juce::StringArray names;
    for (const auto& t : tags)
    {
        const auto c = FirmwareLibrary::categoryFromName (t);
        names.add (c != Category::none ? FirmwareLibrary::categoryName (c) : t);
    }
    if (! names.isEmpty())
        i.facts.push_back ({ "Tags", names.joinIntoString (", ") });
    const auto builtOn = source != nullptr ? source->builtOn() : juce::String();
    if (builtOn.isNotEmpty() || base.isNotEmpty())
        i.facts.push_back ({ "Built on", builtOn.isNotEmpty() ? builtOn : base });
    if (source == nullptr)
        return;
    i.source = source;
    for (const auto& [label, value] : { std::pair<const char*, juce::String> { "Sound", source->sound() },
                                        { "Code from", source->codeFrom() },
                                        { "Findings", source->findingKinds() } })
        if (value.isNotEmpty())
            i.facts.push_back ({ label, value });
}

InfoPanel::Info LibraryView::infoOf (const Item& it) const
{
    InfoPanel::Info i;
    i.key = "local:" + it.file.getFullPathName();
    i.title = it.name() + (isBase (it) ? FirmwareLibrary::kBaseMark : "");
    i.version = it.version();
    i.author = it.listing.author;
    i.about = it.listing.about;
    i.category = FirmwareLibrary::categoryName (it.shownCategory())
               + (it.subcategory.isNotEmpty() ? juce::String (juce::CharPointer_UTF8 (" \xc2\xb7 ")) + it.subcategory : juce::String());
    i.rating = it.rating;
    i.note = it.isPackage ? howListed (it)
           : it.file.hasFileExtension ("rfm1") ? juce::String ("An .rfm1 this host cannot run")
                                               : juce::String ("Not an FM-1 update package");
    addListed (i, it.listing.tags, it.listing.base,
               FirmwareFacts::get().of (it.listing.repo.isNotEmpty() ? it.listing.repo : it.url));
    i.facts.push_back ({ "Format", formatOf (it) });
    if (const auto m = manifestOf (it); m.isObject())
    {
        juce::StringArray authors, folders;
        if (const auto* a = m["authors"].getArray())
            for (const auto& x : *a)
                authors.add (x.toString());
        if (const auto* f = m["folders"].getDynamicObject())
            for (const auto& [folder, access] : f->getProperties())
                folders.add (folder.toString() + (access.toString() == "r" ? " (read)" : " (read, write)"));
        for (const auto& [label, value] : { std::pair<juce::String, juce::String> { "Authors", authors.joinIntoString (", ") },
                                            { "License", m["license"].toString() },
                                            { "Memory", juce::File::descriptionOfSizeInBytes ((juce::int64) m["memory_bytes"]) },
                                            { "Shared folder", folders.joinIntoString (", ") },
                                            { "Built from", m["source_url"].toString() } })
            if (value.isNotEmpty())
                i.facts.push_back ({ label, value });
    }
    i.facts.push_back ({ "File", it.file.getFileName() });
    i.facts.push_back ({ "Folder", shortPath (it.file.getParentDirectory()) });
    i.facts.push_back ({ "Added", formatDay (it.added) });
    i.facts.push_back ({ "Updated", formatDay (it.modified) });
    if (it.launches > 0)
        i.facts.push_back ({ "Launches", juce::String (it.launches) });
    if (it.size > 0)
        i.facts.push_back ({ "Size", juce::File::descriptionOfSizeInBytes (it.size) });
    if (it.identity.isNotEmpty())
        i.facts.push_back ({ "Identity", it.identity });
    if (it.url.isNotEmpty())
    {
        i.facts.push_back ({ "Source", it.url.fromFirstOccurrenceOf ("://", false, false) });
        i.link = it.url;
    }
    if (it.isPackage && it.digest.isNotEmpty())
    {
        i.shotsKey = it.digest;
        i.package = it.file;
    }
    if (cloud != nullptr)
        i.card = cloud->cardOf (it);
    return i;
}

InfoPanel::Info LibraryView::infoOf (const CloudCatalog::Entry& e) const
{
    InfoPanel::Info i;
    i.key = "cloud:" + e.key();
    i.title = e.shownName();
    i.version = e.beta && e.version.isNotEmpty() ? e.version + " beta" : e.version;
    if (e.rfm1)
        i.facts.push_back ({ "Format", e.formatName() });
    i.author = e.author;
    i.about = e.about;
    const auto st = cloud->statusOf (e);
    i.category = FirmwareLibrary::categoryName (cloud->listingOf (e).category);
    i.note = st == CloudCatalog::Status::failed ? "Its download failed: " + cloud->failureOf (e)
           : st == CloudCatalog::Status::installerOnly ? juce::String ("It installs from its own page, with no package to download")
                                                           : juce::String();
    const auto file = cloud->fileOf (e);
    i.facts.push_back ({ "Status", CloudView::statusText (st) });
    if (file != juce::File())
        i.facts.push_back ({ "In library", file.getFileName() });
    addListed (i, e.tags, e.base, FirmwareFacts::get().of (e.repo));
    if (e.date.isNotEmpty())
        i.facts.push_back ({ "Released", e.date });
    if (e.archived)
        i.facts.push_back ({ "Archived", "Its author no longer works on it" });
    if (e.license.isNotEmpty())
        i.facts.push_back ({ "License", e.license });
    if (e.homepage.isNotEmpty() && e.homepage != e.repo)
        i.facts.push_back ({ "Home page", e.homepage.fromFirstOccurrenceOf ("://", false, false) });
    if (e.hub.isNotEmpty())
        i.facts.push_back ({ "Hub", e.hubPage().fromFirstOccurrenceOf ("://", false, false) });
    if (e.repo.isNotEmpty())
    {
        i.facts.push_back ({ "Project", e.repo.fromFirstOccurrenceOf ("://", false, false) });
        i.link = e.repo;
    }

    // its screens by its package's digest: the one in the library has them if it was shown there
    i.shotsKey = CloudCatalog::digestOf (e);
    if (file != juce::File())
    {
        if (i.shotsKey.isEmpty())
            for (const auto& it : items)
                if (it.file == file)
                    i.shotsKey = it.digest;
        i.package = file;
    }
    if (i.shotsKey.isEmpty() && e.downloadable())
        i.shotsKey = "cloud-" + e.key();
    if (file == juce::File() && e.downloadable())
        i.fetch = [c = cloud, e] (juce::MemoryBlock& out) { return c->fetchBytes (e, out); };
    i.card = cloud->cardOf (e);
    return i;
}

void LibraryView::mouseMove (const juce::MouseEvent& e)
{
    int chip = -1;
    for (int i = 0; i < (int) chips.size(); ++i)
        if (chips[(size_t) i].area.contains (e.getPosition()))
            chip = i;
    if (chip != hoveredChip)
    {
        hoveredChip = chip;
        repaint (filterArea);
    }
    const bool over = isCloudShown() && pathArea.contains (e.getPosition());
    if (over != overSource)
    {
        overSource = over;
        setMouseCursor (over ? juce::MouseCursor::PointingHandCursor : juce::MouseCursor::NormalCursor);
        repaint (pathArea);
    }
}

void LibraryView::mouseDown (const juce::MouseEvent& e)
{
    if (isCloudShown() && pathArea.contains (e.getPosition()))
        juce::URL (isRfm1Shown() ? CloudCatalog::kRfm1SourcePage : CloudCatalog::kSourcePage).launchInDefaultBrowser();
    for (const auto& c : chips)
        if (c.area.contains (e.getPosition()))
            return chipClicked (c, e.mods);
}

void LibraryView::mouseExit (const juce::MouseEvent&)
{
    if (hoveredChip >= 0)
    {
        hoveredChip = -1;
        repaint (filterArea);
    }
}

//==============================================================================
bool LibraryView::passesToggles (const Item& it) const
{
    if (ratedOnly && it.rating == 0)
        return false;
    if (newOnly && it.added < juce::Time::getCurrentTime() - juce::RelativeTime::days (kNewDays))
        return false;
    return true;
}

void LibraryView::chipClicked (const Chip& c, const juce::ModifierKeys& mods)
{
    switch (c.kind)
    {
        case Chip::all:
            categoryFilter.clear();
            break;
        case Chip::category:
            if (mods.isCommandDown() || mods.isShiftDown())
            {
                if (categoryFilter.erase (c.cat) == 0)
                    categoryFilter.insert (c.cat);
            }
            else if (categoryFilter.size() == 1 && categoryFilter.count (c.cat) != 0)
                categoryFilter.clear();
            else
                categoryFilter = { c.cat };
            break;
        case Chip::rated:
            ratedOnly = ! ratedOnly;
            break;
        case Chip::recent:
            newOnly = ! newOnly;
            break;
        case Chip::more:
        {
            juce::PopupMenu m;
            juce::Component::SafePointer<LibraryView> safe (this);
            for (const auto& hidden : moreChips)
                m.addItem (hidden.label + "  (" + juce::String (hidden.count) + ")", true, hidden.on, [safe, hidden]
                {
                    if (safe != nullptr)
                        safe->chipClicked (hidden, juce::ModifierKeys::getCurrentModifiers());
                });
            m.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea (localAreaToGlobal (c.area)));
            return;
        }
    }
    refill();
    repaint (filterArea);
}

void LibraryView::layoutChips()
{
    chips.clear();
    moreChips.clear();
    hoveredChip = -1;
    if (filterArea.isEmpty())
        return;
    auto area = filterArea.reduced (10, 6);
    const auto font = theme::font (12.0f);
    auto widthOf = [&font] (const Chip& c)
    {
        const auto text = c.label + (c.count >= 0 ? "  " + juce::String (c.count) : juce::String());
        return (int) std::ceil (juce::GlyphArrangement::getStringWidth (font, text)) + (c.kind == Chip::more ? 32 : 22);
    };

    // at the right, the tiles' sort and the two that narrow any category
    if (sortBox.isVisible())
    {
        sortBox.setBounds (area.removeFromRight (178));
        area.removeFromRight (12);
    }
    for (auto c : { Chip { Chip::recent, Category::none, "New", -1, newOnly },
                    Chip { Chip::rated, Category::none, juce::String (juce::CharPointer_UTF8 ("\xe2\x98\x85 Rated")), -1, ratedOnly } })
    {
        c.area = area.removeFromRight (widthOf (c));
        area.removeFromRight (6);
        chips.push_back (c);
    }
    area.removeFromRight (14);

    // at the left, All and each category there is (none last), as many as fit: the rest under More
    std::vector<Chip> left;
    left.push_back ({ Chip::all, Category::none, "All", togglePassCount, categoryFilter.empty() });
    for (int i = 0; i < FirmwareLibrary::kCategories; ++i)
        if (const auto at = categoryCounts.find ((Category) i); at != categoryCounts.end() && at->second > 0)
            left.push_back ({ Chip::category, (Category) i, FirmwareLibrary::categoryName ((Category) i), at->second,
                              categoryFilter.count ((Category) i) != 0 });
    if (const auto at = categoryCounts.find (Category::none); at != categoryCounts.end() && at->second > 0)
        left.push_back ({ Chip::category, Category::none, "Unsorted", at->second, categoryFilter.count (Category::none) != 0 });

    const Chip moreProbe { Chip::more, Category::none, "More", 99 };
    for (size_t i = 0; i < left.size(); ++i)
    {
        const int w = widthOf (left[i]);
        const bool lastOne = i + 1 == left.size();
        if (w <= area.getWidth() - (lastOne ? 0 : widthOf (moreProbe) + 6))
        {
            left[i].area = area.removeFromLeft (w);
            area.removeFromLeft (6);
            chips.push_back (left[i]);
            continue;
        }
        Chip more { Chip::more, Category::none, "More", 0 };
        for (size_t j = i; j < left.size(); ++j)
        {
            moreChips.push_back (left[j]);
            more.count += left[j].count;
            more.on = more.on || left[j].on;
        }
        more.area = area.removeFromLeft (juce::jmin (area.getWidth(), widthOf (more)));
        if (! more.area.isEmpty())
            chips.push_back (more);
        break;
    }
}

void LibraryView::syncSortBox()
{
    for (int i = 0; i < (int) std::size (kTileSorts); ++i)
        if (kTileSorts[i].column == sortColumn && kTileSorts[i].forwards == sortForwards)
        {
            sortBox.setSelectedId (i + 1, juce::dontSendNotification);
            return;
        }
    sortBox.setText ("Sort: as the table's column", juce::dontSendNotification);
}

void LibraryView::editInDialog (const juce::File& file, bool url)
{
    const auto at = rowOf (file);
    if (at < 0)
        return;
    const auto& it = itemAt (at);
    auto* w = new juce::AlertWindow (url ? "Source URL" : "Firmware Name",
                                     url ? "Where " + it.name() + " comes from" : "Empty: back to the name it gives itself",
                                     juce::MessageBoxIconType::NoIcon, this);
    w->addTextEditor ("text", url ? it.url : it.name());
    w->addButton ("OK", 1, juce::KeyPress (juce::KeyPress::returnKey));
    w->addButton ("Cancel", 0, juce::KeyPress (juce::KeyPress::escapeKey));
    juce::Component::SafePointer<LibraryView> safe (this);
    w->enterModalState (true, juce::ModalCallbackFunction::create ([safe, w, file, url] (int result)
    {
        if (safe == nullptr || result != 1)
            return;
        const auto text = w->getTextEditorContents ("text");
        if (url)
            safe->library.setUrl (file, normalisedUrl (text));
        else
            safe->library.setCustomName (file, text);
    }), true);
}

//==============================================================================
juce::String LibraryView::formatDate (juce::Time t)
{
    if (t.toMilliseconds() == 0)
        return {};
    const int h = t.getHoursInAmPmFormat();
    return t.getMonthName (true) + " " + juce::String (t.getDayOfMonth()) + ", " + juce::String (t.getYear()) + "  "
         + juce::String (h) + ":" + juce::String (t.getMinutes()).paddedLeft ('0', 2) + (t.isAfternoon() ? " PM" : " AM");
}

juce::String LibraryView::formatDay (juce::Time t)
{
    if (t.toMilliseconds() == 0)
        return {};
    return t.formatted ("%Y-%m-%d");
}

juce::String LibraryView::openableUrl (const juce::String& url)
{
    const auto u = url.trim();
    return u.startsWithIgnoreCase ("https://") || u.startsWithIgnoreCase ("http://") ? u : juce::String();
}

juce::String LibraryView::shortPath (const juce::File& f) { return shortPathText (f); }
juce::String LibraryView::revealText() { return revealMenuText(); }
juce::Path LibraryView::linkIcon (juce::Rectangle<float> r) { return linkIconPath (r); }
juce::Path LibraryView::globeIcon (juce::Rectangle<float> r) { return globeIconPath (r); }

juce::String LibraryView::middleEllipsis (const juce::String& text, const juce::Font& font, float width)
{
    auto widthOf = [&font] (const juce::String& s) { return juce::GlyphArrangement::getStringWidth (font, s); };
    if (widthOf (text) <= width)
        return text;
    const juce::String dots = juce::String::charToString ((juce::juce_wchar) 0x2026);
    auto cut = [&text, &dots] (int keep) { return text.substring (0, (keep + 1) / 2) + dots + text.substring (text.length() - keep / 2); };
    int lo = 0, hi = text.length() - 1;
    while (lo < hi)
    {
        const int mid = (lo + hi + 1) / 2;
        if (widthOf (cut (mid)) <= width)
            lo = mid;
        else
            hi = mid - 1;
    }
    return cut (lo);
}

//==============================================================================
void LibraryView::changeListenerCallback (juce::ChangeBroadcaster* from)
{
    infoStale = true;
    if (cloud != nullptr && from == cloud)
    {
        refreshButton.setEnabled (! cloud->isFetching());
        return;
    }
    refill();
}

void LibraryView::refill()
{
    const auto selected = selectedFiles();
    items = library.items();
    rows.clear();
    categoryCounts.clear();
    togglePassCount = 0;

    juce::StringArray words;
    words.addTokens (search.getText(), " ", "\"");
    words.removeEmptyStrings();
    for (int i = 0; i < (int) items.size(); ++i)
    {
        const auto& it = items[(size_t) i];
        const bool matches = std::all_of (words.begin(), words.end(), [&it] (const juce::String& w)
        {
            return it.name().containsIgnoreCase (w) || it.file.getFileName().containsIgnoreCase (w)
                || it.listing.author.containsIgnoreCase (w) || it.listing.about.containsIgnoreCase (w)
                || it.listing.base.containsIgnoreCase (w)
                || FirmwareLibrary::categoryName (it.shownCategory()).containsIgnoreCase (w) || it.subcategory.containsIgnoreCase (w);
        });
        if (! matches || ! passesToggles (it))
            continue;
        ++togglePassCount;
        ++categoryCounts[it.shownCategory()];
        if (categoryFilter.empty() || categoryFilter.count (it.shownCategory()) != 0)
            rows.push_back (i);
    }
    resort();

    table.updateContent();
    juce::SparseSet<int> sel;
    for (const auto& f : selected)
        if (const int r = rowOf (f); r >= 0)
            sel.addRange ({ r, r + 1 });
    table.setSelectedRows (sel, juce::dontSendNotification);
    table.repaint();
    tiles->update (tileViewport.getWidth() - tileViewport.getScrollBarThickness());
    syncSortBox();
    layoutChips();
    updateStatus();
}

void LibraryView::resort()
{
    auto text = [] (const Item& it, int column) -> juce::String
    {
        switch (column)
        {
            case fileName:     return it.file.getFileName();
            case firmwareName: return it.name();
            case version:      return it.version();
            case author:       return it.listing.author;
            case description:  return it.listing.about;
            case category:     return FirmwareLibrary::categoryName (it.shownCategory());
            case subcategory:  return it.subcategory;
            case builtOn:      return it.listing.base;
            case sourceUrl:    return it.url;
            case format:       return formatOf (it);
            default:           return {};
        }
    };
    auto unset = [] (const Item& it, int column)
    {
        return (column == category && it.shownCategory() == Category::none) || (column == rating && it.rating == 0)
            || (column == sourceUrl && it.url.isEmpty()) || (column == version && it.version().isEmpty())
            || (column == author && it.listing.author.isEmpty()) || (column == description && it.listing.about.isEmpty())
            || (column == subcategory && it.subcategory.isEmpty()) || (column == builtOn && it.listing.base.isEmpty())
            || (column == launches && it.launches == 0);
    };

    const int col = sortColumn;
    const int dir = sortForwards ? 1 : -1;
    std::stable_sort (rows.begin(), rows.end(), [&] (int ia, int ib)
    {
        const auto& a = items[(size_t) ia];
        const auto& b = items[(size_t) ib];
        // what has no value comes last whichever way it sorts
        if (unset (a, col) != unset (b, col))
            return unset (b, col);
        int c = 0;
        switch (col)
        {
            case dateAdded:   c = (int) juce::jlimit<juce::int64> (-1, 1, a.added.toMilliseconds() - b.added.toMilliseconds()); break;
            case dateUpdated: c = (int) juce::jlimit<juce::int64> (-1, 1, a.modified.toMilliseconds() - b.modified.toMilliseconds()); break;
            case rating:      c = a.rating - b.rating; break;
            case launches:    c = a.launches - b.launches; break;
            default:          c = text (a, col).compareNatural (text (b, col)); break;
        }
        if (c != 0)
            return c * dir < 0;
        // within a category its sub categories (none last), then the names A to Z
        if (col == category)
        {
            if (a.subcategory.isEmpty() != b.subcategory.isEmpty())
                return b.subcategory.isEmpty();
            if (const int s = a.subcategory.compareNatural (b.subcategory); s != 0)
                return s < 0;
        }
        if (col == category || col == subcategory)
            if (const int n = a.name().compareNatural (b.name()); n != 0)
                return n < 0;
        return a.file.getFileName().compareNatural (b.file.getFileName()) < 0;
    });
}

void LibraryView::setSearch (const juce::String& s)
{
    search.setText (s, true);
    refill();
}

void LibraryView::sortBy (Column c, bool forwards)
{
    table.getHeader().setSortColumnId (c, forwards);
    sortOrderChanged (c, forwards);
}

void LibraryView::sortOrderChanged (int column, bool forwards)
{
    sortColumn = column;
    sortForwards = forwards;
    refill();
}

int LibraryView::rowOf (const juce::File& f) const
{
    for (int r = 0; r < numRows(); ++r)
        if (itemAt (r).file == f)
            return r;
    return -1;
}

juce::Array<juce::File> LibraryView::selectedFiles() const
{
    juce::Array<juce::File> files;
    for (int i = 0; i < table.getNumSelectedRows(); ++i)
        if (const int r = table.getSelectedRow (i); juce::isPositiveAndBelow (r, numRows()))
            files.add (itemAt (r).file);
    return files;
}

void LibraryView::updateStatus()
{
    const int total = (int) items.size(), shown = numRows();
    const auto root = library.getRoot();
    if (root == juce::File())
        status = "No folder set";
    else if (library.isRootMissing())
        status = "The folder is not there: " + shortPath (root);
    else if (library.isScanning())
        status = juce::String (total) + " firmware" + (total == 1 ? "" : "s") + "  -  scanning the folder...";
    else if (shown != total)
        status = juce::String (shown) + " of " + juce::String (total) + " firmwares";
    else
        status = juce::String (total) + " firmware" + (total == 1 ? "" : "s");

    if (root == juce::File())
        emptyNote = "Set Path... picks the folder your firmwares (.fwsc, .rfm1) are in. It is searched, subfolders and all.";
    else if (library.isRootMissing())
        emptyNote = "The library's folder is not there. Is its drive connected?";
    else if (total == 0)
        emptyNote = library.isScanning() ? "Looking through the folder..." : "No .fwsc or .rfm1 files in this folder or under it.";
    else if (shown == 0 && filtering())
        emptyNote = search.getText().trim().isEmpty() ? juce::String ("No firmware passes these filters. All shows every one.")
                                                      : "No firmware with \"" + search.getText().trim() + "\" passes these filters.";
    else if (shown == 0)
        emptyNote = "No firmware's name has \"" + search.getText().trim() + "\" in it.";
    else
        emptyNote = {};
    note.setText (emptyNote, juce::dontSendNotification);
    note.setVisible (emptyNote.isNotEmpty() && ! isCloudShown());

    pathButton.setButtonText (root == juce::File() ? "Set Path..." : "Change...");
    rescanButton.setEnabled (root != juce::File() && ! library.isScanning());
    const auto older = library.olderVersions().size();
    cleanButton.setEnabled (older > 0 && ! library.isScanning());
    cleanButton.setTooltip (older == 0 ? juce::String ("Deletes a firmware with the name of a newer one: none has one now")
                                       : juce::String ((int) older) + (older == 1 ? " firmware has" : " firmwares have")
                                             + " the name of a newer one (by version, else by date updated): delete "
                                             + (older == 1 ? "it" : "them"));
    repaint();
}

//==============================================================================
void LibraryView::paint (juce::Graphics& g)
{
    g.fillAll (theme::room);
    auto b = getLocalBounds();
    const auto bar = b.removeFromTop (kBarH);
    g.setColour (theme::header);
    g.fillRect (bar);
    if (info.isVisible())
        b.removeFromRight (info.getWidth());
    const auto foot = b.removeFromBottom (kStatusH);
    g.fillRect (foot);
    g.setColour (juce::Colours::black);
    g.fillRect (bar.withTop (bar.getBottom() - 1));
    g.fillRect (foot.withHeight (1));

    if (! filterArea.isEmpty())
    {
        g.setColour (theme::header.brighter (0.035f));
        g.fillRect (filterArea.withTrimmedBottom (1));
        g.setColour (juce::Colours::black);
        g.fillRect (filterArea.withTop (filterArea.getBottom() - 1));
        const auto chipFont = theme::font (12.0f), countFont = theme::font (11.0f);
        for (int i = 0; i < (int) chips.size(); ++i)
        {
            const auto& c = chips[(size_t) i];
            const auto r = c.area.toFloat();
            const bool hot = i == hoveredChip;
            g.setColour (c.on ? theme::amber : hot ? theme::tray.brighter (0.25f) : theme::tray);
            g.fillRoundedRectangle (r, r.getHeight() * 0.5f);
            auto text = c.area.reduced (11, 0);
            if (c.kind == Chip::more)
            {
                juce::Path arrow;
                const auto a = juce::Rectangle<float> ((float) text.getRight() - 7.0f, r.getCentreY() - 2.0f, 7.0f, 4.0f);
                arrow.addTriangle (a.getTopLeft(), a.getTopRight(), a.getBottomLeft().withX (a.getCentreX()));
                g.setColour (c.on ? theme::header : theme::silk);
                g.fillPath (arrow);
                text.removeFromRight (10);
            }
            const auto labelW = (int) std::ceil (juce::GlyphArrangement::getStringWidth (chipFont, c.label));
            g.setFont (chipFont);
            g.setColour (c.on ? theme::header : hot ? juce::Colours::white : theme::silk);
            g.drawText (c.label, text.removeFromLeft (labelW), juce::Justification::centredLeft, false);
            if (c.count >= 0)
            {
                g.setFont (countFont);
                g.setColour (c.on ? theme::header.withAlpha (0.7f) : theme::dimSilk);
                g.drawText (juce::String (c.count), text, juce::Justification::centredRight, false);
            }
        }
    }

    g.setColour (theme::dimSilk);
    g.setFont (theme::font (10.0f, true));
    const bool cloudShown = isCloudShown();
    g.drawText (cloudShown ? "LIST" : "FOLDER", labelArea, juce::Justification::centredLeft);

    const auto font = theme::font (13.0f);
    g.setFont (font);
    if (cloudShown)
    {
        const juce::String source (isRfm1Shown() ? "RemoteFM1FW  -  the .rfm1 catalog" : "mutant.cloud  -  firmware.json");
        g.setColour (overSource ? theme::amber : theme::silk);
        g.strokePath (linkIcon (pathArea.toFloat().withWidth (18.0f).reduced (3.0f, 0.0f).withSizeKeepingCentre (12.0f, 12.0f)),
                      juce::PathStrokeType (1.2f));
        g.drawText (middleEllipsis (source, font, (float) pathArea.getWidth() - 22.0f), pathArea.withTrimmedLeft (22),
                    juce::Justification::centredLeft, false);
        return;
    }

    const auto root = library.getRoot();
    g.setColour (root == juce::File() ? theme::dimSilk : library.isRootMissing() ? theme::warn : theme::silk);
    const auto text = root == juce::File() ? juce::String ("none set") : shortPath (root);
    g.drawText (middleEllipsis (text, font, (float) pathArea.getWidth()), pathArea, juce::Justification::centredLeft, false);

    const auto small = theme::font (11.5f);
    const juce::String hint ("Double-click loads into the selected engine  -  right-click for more");
    const auto line = foot.reduced (12, 0);
    g.setFont (small);
    g.setColour (library.isRootMissing() ? theme::warn : theme::dimSilk);
    g.drawText (status, line, juce::Justification::centredLeft, true);
    if (juce::GlyphArrangement::getStringWidth (small, status) + juce::GlyphArrangement::getStringWidth (small, hint) + 40.0f
        < (float) line.getWidth())
    {
        g.setColour (theme::dimSilk.withAlpha (0.7f));
        g.drawText (hint, line, juce::Justification::centredRight, false);
    }
}

void LibraryView::resized()
{
    auto b = getLocalBounds();
    auto bar = b.removeFromTop (kBarH).reduced (8, 7);
    const bool infoFits = library.isInfoShown() && getWidth() >= kInfoMinWidth;
    if (infoFits != info.isVisible())
        infoStale = true;
    info.setVisible (infoFits);
    infoButton.setEnabled (getWidth() >= kInfoMinWidth);
    if (infoFits)
        info.setBounds (b.removeFromRight (InfoPanel::kWidth));
    if (cloudTable != nullptr)
        cloudTable->setBounds (b);
    filterArea = isCloudShown() ? juce::Rectangle<int>() : b.removeFromTop (kFilterH);
    b.removeFromBottom (kStatusH);
    table.setBounds (b);
    tileViewport.setBounds (b);
    tiles->update (b.getWidth() - tileViewport.getScrollBarThickness());
    note.setBounds (b.withTrimmedTop (areTilesShown() ? 30 : table.getHeaderHeight() + 30).withHeight (60).reduced (24, 0));
    sortBox.setVisible (areTilesShown() && ! isCloudShown());

    if (cloud != nullptr)
    {
        localTab.setBounds (bar.removeFromLeft (kTabW));
        cloudTab.setBounds (bar.removeFromLeft (kTabW));
        cloudRfm1Tab.setBounds (bar.removeFromLeft (kTabW + 34));
        bar.removeFromLeft (14);
    }
    else
    {
        bar.removeFromLeft (4);
    }
    labelArea = bar.removeFromLeft (52);
    infoButton.setBounds (bar.removeFromRight (52));
    bar.removeFromRight (6);
    tilesButton->setBounds (bar.removeFromRight (34));
    bar.removeFromRight (8);
    search.setBounds (bar.removeFromRight (juce::jlimit (140, 260, bar.getWidth() / 3)));
    bar.removeFromRight (16);
    if (isCloudShown())
    {
        refreshButton.setBounds (bar.removeFromRight (70));
    }
    else
    {
        rescanButton.setBounds (bar.removeFromRight (70));
        bar.removeFromRight (6);
        cleanButton.setBounds (bar.removeFromRight (86));
        bar.removeFromRight (6);
        pathButton.setBounds (bar.removeFromRight (90));
    }
    bar.removeFromRight (10);
    pathArea = bar;
    layoutChips();
}

//==============================================================================
void LibraryView::paintRowBackground (juce::Graphics& g, int row, int w, int h, bool selected)
{
    g.setColour (selected ? theme::amber.withAlpha (0.22f) : (row % 2 == 0 ? rowA : rowB));
    g.fillRect (0, 0, w, h);
    if (selected)
    {
        g.setColour (theme::amber.withAlpha (0.8f));
        g.fillRect (0, 0, 2, h);
    }
}

void LibraryView::paintCell (juce::Graphics& g, int row, int column, int w, int h, bool selected)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return;
    const auto& it = itemAt (row);
    const auto r = juce::Rectangle<int> (w, h).reduced (8, 0);
    g.setFont (theme::font (12.5f));

    switch (column)
    {
        case fileName:
            g.setColour (selected ? juce::Colours::white : theme::silk);
            g.drawText (it.file.getFileName(), r, juce::Justification::centredLeft, true);
            break;
        case firmwareName:
            if (it.file == editingName)
                break;
        {
            const auto bold = theme::font (12.5f, true);
            g.setFont (bold);
            g.setColour (! it.isPackage ? theme::warn : selected ? juce::Colours::white : theme::silk);
            g.drawText (it.name(), r, juce::Justification::centredLeft, true);
            if (isBase (it))
            {
                g.setFont (theme::font (12.5f));
                g.setColour (theme::dimSilk);
                g.drawText (FirmwareLibrary::kBaseMark, r.withTrimmedLeft ((int) std::ceil (juce::GlyphArrangement::getStringWidth (bold, it.name()))),
                            juce::Justification::centredLeft, true);
            }
            break;
        }
        case version:
            // the lists' version is the one they give its bytes; its own is only what it is named
            g.setColour (it.listing.exact() ? theme::silk : theme::dimSilk);
            g.drawText (it.version().isNotEmpty() ? it.version() : juce::String ("-"), r, juce::Justification::centredLeft, true);
            break;
        case author:
            g.setColour (theme::silk);
            g.drawText (it.listing.author, r, juce::Justification::centredLeft, true);
            break;
        case description:
            g.setColour (theme::dimSilk);
            g.drawText (it.listing.about, r, juce::Justification::centredLeft, true);
            break;
        case builtOn:
            g.setColour (theme::silk);
            g.drawText (it.listing.base, r, juce::Justification::centredLeft, true);
            break;
        case format:
            g.setColour (it.isFantasy() ? theme::amber : theme::dimSilk);
            g.drawText (formatOf (it), r, juce::Justification::centredLeft, true);
            break;
        case launches:
            g.setColour (it.launches > 0 ? theme::silk : theme::dimSilk.withAlpha (0.6f));
            g.drawText (it.launches > 0 ? juce::String (it.launches) : juce::String ("-"), r, juce::Justification::centredRight, true);
            break;
        case dateAdded:
        case dateUpdated:
            g.setColour (theme::dimSilk);
            g.drawText (formatDay (column == dateAdded ? it.added : it.modified), r, juce::Justification::centredLeft, true);
            break;
        case category:
        {
            const auto shown = it.shownCategory();
            const bool none = shown == Category::none;
            g.setColour (none ? theme::dimSilk.withAlpha (0.6f) : it.category == Category::none ? theme::dimSilk : theme::silk);
            g.drawText (none ? juce::String ("-") : FirmwareLibrary::categoryName (shown), r.withTrimmedRight (12),
                        juce::Justification::centredLeft, true);
            juce::Path arrow;
            const auto a = juce::Rectangle<float> ((float) (w - 16), (float) h * 0.5f - 2.0f, 7.0f, 4.0f);
            arrow.addTriangle (a.getTopLeft(), a.getTopRight(), a.getBottomLeft().withX (a.getCentreX()));
            g.setColour (theme::dimSilk.withAlpha (0.7f));
            g.fillPath (arrow);
            break;
        }
        case subcategory:
        {
            const bool has = ! FirmwareLibrary::subcategoriesOf (it.shownCategory()).isEmpty();
            const bool none = it.subcategory.isEmpty();
            g.setColour (none ? theme::dimSilk.withAlpha (0.6f) : theme::silk);
            g.drawText (none ? juce::String ("-") : it.subcategory, r.withTrimmedRight (has ? 12 : 0), juce::Justification::centredLeft, true);
            if (has)
            {
                juce::Path arrow;
                const auto a = juce::Rectangle<float> ((float) (w - 16), (float) h * 0.5f - 2.0f, 7.0f, 4.0f);
                arrow.addTriangle (a.getTopLeft(), a.getTopRight(), a.getBottomLeft().withX (a.getCentreX()));
                g.setColour (theme::dimSilk.withAlpha (0.7f));
                g.fillPath (arrow);
            }
            break;
        }
        default:
            break;
    }
}

juce::Component* LibraryView::refreshComponentForCell (int row, int column, bool, juce::Component* existing)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
    {
        delete existing;
        return nullptr;
    }
    const auto& it = itemAt (row);

    if (column == rating)
    {
        auto* stars = dynamic_cast<Stars*> (existing);
        if (stars == nullptr)
        {
            delete existing;
            stars = new Stars (*this);
        }
        stars->update (row, it.file, it.rating);
        return stars;
    }
    if (column == sourceUrl)
    {
        auto* link = dynamic_cast<Link*> (existing);
        if (link == nullptr)
        {
            delete existing;
            link = new Link (*this);
        }
        link->update (row, it.file, it.url);
        return link;
    }
    if (column == firmwareName && it.file == editingName)
    {
        if (auto* ed = dynamic_cast<NameEditor*> (existing); ed != nullptr && ed->getFile() == it.file)
            return ed;
        delete existing;
        return new NameEditor (*this, it.file, it.name());
    }
    delete existing;
    return nullptr;
}

juce::String LibraryView::getCellTooltip (int row, int column)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return {};
    const auto& it = itemAt (row);
    switch (column)
    {
        case fileName:
            return it.file.getFullPathName();
        case firmwareName:
            if (! it.isPackage)
                return "Not an FM-1 update package";
        {
            juce::StringArray lines;
            if (it.customName.isNotEmpty())
                lines.add ("Your name for it (the lists': " + it.defaultName() + ")");
            if (const auto how = howListed (it); how.isNotEmpty())
                lines.add (how);
            else if (it.customName.isEmpty())
                lines.add ("No list knows it: this is its file's name");
            if (it.parsedName.isNotEmpty())
                lines.add ("It names itself " + it.parsedName);
            if (it.identity.isNotEmpty())
                lines.add ("Package identity " + it.identity);
            return lines.joinIntoString ("\n");
        }
        case version:
            if (it.listing.exact())
                return "The lists' version of these bytes";
            return it.version().isNotEmpty() ? "The version in its file's name" : juce::String();
        case author:
            return howListed (it);
        case description:
            return it.listing.about.isNotEmpty() ? it.listing.about + "\n\n" + howListed (it) : juce::String();
        case builtOn:
            if (it.listing.base.isNotEmpty())
                return "Made from " + it.listing.base + "'s code, as the Cloud list says";
            return isBase (it) ? juce::String ("Others are built on it") : juce::String();
        case format:
            return it.isFantasy() ? "A Fantasy CFW: a native firmware (.rfm1) that runs only in hosts, with more memory "
                                    "and the shared RemoteFM1 folder (its samples and data)"
                 : it.isRfm1() ? "A native firmware (.rfm1): built for this computer and run on wasm3, not emulated"
                               : "An FM-1 firmware package (.fwsc), run on the emulated FM-1";
        case launches:
            return it.launches == 1 ? juce::String ("Loaded into an engine once")
                                    : "Loaded into an engine " + juce::String (it.launches) + " times";
        case dateAdded:
            return "Found in the library " + formatDate (it.added);
        case dateUpdated:
            return "The file last changed " + formatDate (it.modified);
        case category:
            return it.category == Category::none && it.listing.category != Category::none
                ? "The Hub's kind for it. Click to pick its category" : "Click to pick its category";
        case subcategory:
            if (FirmwareLibrary::subcategoriesOf (it.shownCategory()).isEmpty())
                return it.shownCategory() == Category::none ? "Pick a category first"
                                                            : FirmwareLibrary::categoryName (it.shownCategory()) + " has no sub categories yet";
            return "Click to pick what kind of " + FirmwareLibrary::categoryName (it.shownCategory()).toLowerCase() + " it is";
        default:
            return {};
    }
}

juce::String LibraryView::howListed (const FirmwareLibrary::Item& it)
{
    using How = FirmwareLibrary::Listing::How;
    const auto list = it.listing.ref.startsWith ("hub:") ? juce::String ("the FM-1 Firmware Hub") : juce::String ("the Cloud list");
    switch (it.listing.how)
    {
        case How::download: return "Downloaded from " + list + " as " + it.listing.name;
        case How::checksum: return "Byte for byte " + it.listing.name + " " + it.listing.version + " on " + list;
        case How::name:     return "Its file is named for " + it.listing.name + " on " + list;
        case How::none:     break;
    }
    return {};
}

//==============================================================================
void LibraryView::cellClicked (int row, int column, const juce::MouseEvent& e)
{
    if (e.mods.isPopupMenu())
        showRowMenu (row);
    else if (column == category)
        showCategoryMenu (row);
    else if (column == subcategory)
        showSubcategoryMenu (row);
}

void LibraryView::cellDoubleClicked (int row, int column, const juce::MouseEvent&)
{
    if (column != category && column != subcategory && juce::isPositiveAndBelow (row, numRows()))
        loadInto (engines.selected(), itemAt (row).file);
}

void LibraryView::backgroundClicked (const juce::MouseEvent&)
{
    table.deselectAllRows();
}

void LibraryView::returnKeyPressed (int lastRow)
{
    if (juce::isPositiveAndBelow (lastRow, numRows()))
        loadInto (engines.selected(), itemAt (lastRow).file);
}

void LibraryView::deleteKeyPressed (int)
{
    confirmTrash (selectedFiles());
}

juce::var LibraryView::getDragSourceDescription (const juce::SparseSet<int>& selected)
{
    return selected.isEmpty() ? juce::var() : juce::var ("fm1c-library");
}

bool LibraryView::shouldDropFilesWhenDraggedExternally (const juce::DragAndDropTarget::SourceDetails&,
                                                        juce::StringArray& files, bool& canMoveFiles)
{
    for (const auto& f : selectedFiles())
        files.add (f.getFullPathName());
    canMoveFiles = false;
    return ! files.isEmpty();
}

void LibraryView::selectForMenu (int row)
{
    if (! table.isRowSelected (row))
        table.selectRow (row);
}

void LibraryView::loadInto (int slot, const juce::File& file)
{
    if (juce::isPositiveAndBelow (slot, engines.count()))
        engines.load (slot, file);
}

void LibraryView::showRowMenu (int row)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return;
    const auto file = itemAt (row).file;
    const auto files = selectedFiles().contains (file) ? selectedFiles() : juce::Array<juce::File> { file };
    juce::Component::SafePointer<LibraryView> safe (this);

    juce::PopupMenu m;
    m.addSectionHeader (itemAt (row).name());
    juce::PopupMenu load;
    for (int i = 0; i < engines.count(); ++i)
        load.addItem (engines.label (i), [safe, i, file] { if (safe) safe->loadInto (i, file); });
    m.addSubMenu ("Load to Engine", load);
    if (flashToDevice)
        m.addItem ("Flash to FM-1...", [safe, file, fn = flashToDevice] { if (safe) fn (file); });
    m.addSeparator();

    const auto cats = categoryMenu (files);
    m.addSubMenu (files.size() > 1 ? "Category  (" + juce::String (files.size()) + " firmwares)" : juce::String ("Category"), cats);
    m.addItem ("Edit Firmware Name...", [safe, file] { if (safe) safe->editName (safe->rowOf (file)); });
    m.addItem ("Edit Source URL...", [safe, file] { if (safe) safe->editUrl (safe->rowOf (file)); });
    m.addSeparator();
    m.addItem (revealText(), [file] { file.revealToUser(); });
    m.addItem (files.size() > 1 ? "Delete " + juce::String (files.size()) + " Firmwares..." : juce::String ("Delete..."),
               [safe, files] { if (safe) safe->confirmTrash (files); });

    m.showMenuAsync (juce::PopupMenu::Options().withMousePosition());
}

juce::PopupMenu LibraryView::categoryMenu (const juce::Array<juce::File>& files)
{
    juce::Component::SafePointer<LibraryView> safe (this);
    auto all = [this, &files] (Category c, const juce::String* sub)
    {
        for (const auto& f : files)
            if (const int r = rowOf (f); r < 0 || itemAt (r).category != c || (sub != nullptr && itemAt (r).subcategory != *sub))
                return false;
        return true;
    };
    auto set = [safe, files] (Category c, const juce::String& sub)
    {
        return [safe, files, c, sub]
        {
            if (safe)
                for (const auto& f : files)
                    safe->library.setCategory (f, c, sub);
        };
    };

    juce::PopupMenu m;
    m.addItem ("None", true, all (Category::none, nullptr), set (Category::none, {}));
    m.addSeparator();
    for (int i = 0; i < FirmwareLibrary::kCategories; ++i)
    {
        const auto c = (Category) i;
        const auto name = FirmwareLibrary::categoryName (c);
        const auto& subs = FirmwareLibrary::subcategoriesOf (c);
        if (subs.isEmpty())
        {
            m.addItem (name, true, all (c, nullptr), set (c, {}));
            continue;
        }
        juce::PopupMenu sub;
        const juce::String plain;
        sub.addItem (name + " (no sub category)", true, all (c, &plain), set (c, {}));
        sub.addSeparator();
        for (const auto& s : subs)
            sub.addItem (s, true, all (c, &s), set (c, s));
        m.addSubMenu (name, sub, true, juce::Image(), all (c, nullptr));
    }
    return m;
}

void LibraryView::showCategoryMenu (int row)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return;
    const auto file = itemAt (row).file;
    const auto files = selectedFiles().contains (file) ? selectedFiles() : juce::Array<juce::File> { file };
    const auto cell = table.getCellPosition (category, row, true);
    categoryMenu (files).showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea (table.localAreaToGlobal (cell)));
}

void LibraryView::showSubcategoryMenu (int row)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return;
    const auto& it = itemAt (row);
    const auto file = it.file;
    const auto files = selectedFiles().contains (file) ? selectedFiles() : juce::Array<juce::File> { file };
    const auto shown = it.shownCategory();
    const auto& subs = FirmwareLibrary::subcategoriesOf (shown);
    juce::Component::SafePointer<LibraryView> safe (this);

    juce::PopupMenu m;
    if (subs.isEmpty())
    {
        m.addItem (shown == Category::none ? juce::String ("Pick a category first")
                                           : FirmwareLibrary::categoryName (shown) + " has no sub categories yet", false, false, [] {});
    }
    else
    {
        m.addSectionHeader (FirmwareLibrary::categoryName (shown));
        auto add = [&] (const juce::String& text, const juce::String& sub)
        {
            const bool ticked = std::all_of (files.begin(), files.end(), [this, &sub] (const juce::File& f)
            {
                const int r = rowOf (f);
                return r >= 0 && itemAt (r).subcategory == sub;
            });
            m.addItem (text, true, ticked, [safe, files, sub]
            {
                if (safe)
                    for (const auto& f : files)
                        safe->library.setSubcategory (f, sub);
            });
        };
        add ("None", {});
        m.addSeparator();
        for (const auto& s : subs)
            add (s, s);
    }
    const auto cell = table.getCellPosition (subcategory, row, true);
    m.showMenuAsync (juce::PopupMenu::Options().withTargetScreenArea (table.localAreaToGlobal (cell)));
}

void LibraryView::editName (int row)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return;
    if (areTilesShown())
        return editInDialog (itemAt (row).file, false);
    editingName = itemAt (row).file;
    table.scrollToEnsureRowIsOnscreen (row);
    table.updateContent();
}

void LibraryView::editUrl (int row)
{
    if (! juce::isPositiveAndBelow (row, numRows()))
        return;
    if (areTilesShown())
        return editInDialog (itemAt (row).file, true);
    table.scrollToEnsureRowIsOnscreen (row);
    if (auto* link = dynamic_cast<Link*> (table.getCellComponent (sourceUrl, row)))
        link->beginEdit();
}

void LibraryView::confirmTrash (const juce::Array<juce::File>& files)
{
    if (files.isEmpty())
        return;
    const auto what = files.size() == 1 ? "\"" + files[0].getFileName() + "\"" : juce::String (files.size()) + " firmwares";
    const auto options = juce::MessageBoxOptions::makeOptionsOkCancel (
        juce::MessageBoxIconType::WarningIcon, "Delete " + what + "?",
        juce::String (files.size() == 1 ? "The file moves" : "The files move")
            + " to the Trash, and the library forgets the rating, category and source URL.",
        "Delete", "Cancel", this);
    juce::Component::SafePointer<LibraryView> safe (this);
    confirmBox = juce::AlertWindow::showScopedAsync (options, [safe, files] (int result)
    {
        if (safe == nullptr || result != 1)
            return;
        juce::StringArray failed;
        for (const auto& f : files)
            if (! safe->library.trash (f))
                failed.add (f.getFileName());
        if (! failed.isEmpty())
            juce::AlertWindow::showAsync (juce::MessageBoxOptions::makeOptionsOk (juce::MessageBoxIconType::WarningIcon,
                                                                                  "Could not delete",
                                                                                  failed.joinIntoString ("\n"), {},
                                                                                  safe.getComponent()),
                                          nullptr);
    });
}

void LibraryView::confirmCleanUp()
{
    const auto older = library.olderVersions();
    if (older.empty())
        return;
    auto described = [this] (const juce::File& f)
    {
        for (const auto& it : items)
            if (it.file == f)
                return f.getFileName() + (it.version().isNotEmpty() ? " (" + it.version() + ")" : juce::String());
        return f.getFileName();
    };
    constexpr size_t kShown = 12;
    juce::StringArray lines;
    for (size_t i = 0; i < juce::jmin (older.size(), kShown); ++i)
        lines.add (described (older[i].file) + "  -  keeps " + described (older[i].keep));
    if (older.size() > kShown)
        lines.add ("and " + juce::String ((int) (older.size() - kShown)) + " more");

    const auto what = older.size() == 1 ? juce::String ("1 older firmware") : juce::String ((int) older.size()) + " older firmwares";
    const auto options = juce::MessageBoxOptions::makeOptionsOkCancel (
        juce::MessageBoxIconType::WarningIcon, "Delete " + what + "?",
        juce::String (older.size() == 1 ? "It has" : "Each has")
            + " the name of a newer one (by version, else by date updated), and moves to the Trash. Its launches go to the "
              "one kept, and its rating, category and source URL if that one has none.\n\n" + lines.joinIntoString ("\n"),
        "Delete", "Cancel", this);
    juce::Component::SafePointer<LibraryView> safe (this);
    confirmBox = juce::AlertWindow::showScopedAsync (options, [safe, older] (int result)
    {
        if (safe == nullptr || result != 1)
            return;
        juce::StringArray failed;
        for (const auto& o : older)
            if (! safe->library.replace (o.file, o.keep))
                failed.add (o.file.getFileName());
        if (! failed.isEmpty())
            juce::AlertWindow::showAsync (juce::MessageBoxOptions::makeOptionsOk (juce::MessageBoxIconType::WarningIcon,
                                                                                  "Could not delete",
                                                                                  failed.joinIntoString ("\n"), {},
                                                                                  safe.getComponent()),
                                          nullptr);
    });
}

void LibraryView::choosePath()
{
    const auto root = library.getRoot();
    chooser = std::make_unique<juce::FileChooser> (
        "The folder your firmwares are in (searched with its subfolders)",
        root.isDirectory() ? root : juce::File::getSpecialLocation (juce::File::userDocumentsDirectory));
    juce::Component::SafePointer<LibraryView> safe (this);
    chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                          [safe] (const juce::FileChooser& fc)
    {
        const auto dir = fc.getResult();
        if (safe != nullptr && dir.isDirectory())
            safe->library.setRoot (dir);
    });
}

//==============================================================================
LibraryWindow::LibraryWindow (FirmwareLibrary& lib, CloudCatalog* cloud, LibraryView::Engines engines, ScreenCache* screens)
    : juce::DocumentWindow ("Firmware Library", theme::room, juce::DocumentWindow::allButtons, true), library (lib)
{
    setUsingNativeTitleBar (true);
    setContentOwned (new LibraryView (lib, std::move (engines), cloud, screens), false);
    setResizable (true, false);
    setResizeLimits (560, 260, 16000, 16000);
    if (! restoreWindowStateFromString (lib.getWindowState()))
        centreWithSize (1180, 640);
    restored = true;
    startTimer (250);
    timerCallback();
}

LibraryWindow::~LibraryWindow()
{
    stopTimer();
    keepState();
    view().saveColumns();
}

void LibraryWindow::show()
{
    setVisible (true);
    setMinimised (false);
    toFront (true);
    view().refreshFromLibrary();
}

void LibraryWindow::closeButtonPressed()
{
    keepState();
    view().saveColumns();
    library.flush();
    setVisible (false);
}

void LibraryWindow::moved()
{
    juce::DocumentWindow::moved();
    keepState();
}

void LibraryWindow::resized()
{
    juce::DocumentWindow::resized();
    keepState();
}

void LibraryWindow::keepState()
{
    if (restored && isOnDesktop() && ! isMinimised())
        library.setWindowState (getWindowStateAsString());
}

void LibraryWindow::timerCallback()
{
    // float over the host's own windows while it is the application in front, not over others'
    const bool front = juce::Process::isForegroundProcess();
    if (front != isAlwaysOnTop())
        setAlwaysOnTop (front);
}
} // namespace fm1c
