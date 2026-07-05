// =============================================================================
// ReadingRoom — v3  (shutdown-fix build)
// Features: Edit Book, Reading Stats, Bookmarks, Ambient Audio Player,
//           Fullscreen/Windowed Toggle (Options screen)
// Compiler: MSVC (Visual Studio), C++17
// Dependencies: SFML 2.x (Graphics + Audio), Dear ImGui + imgui-SFML, PDFium
//
// FIX: Access-violation on exit after book interaction.
//   Root cause: sf::Texture objects stored in the global g_textureCache were
//   being destroyed AFTER the sf::RenderWindow (and its OpenGL context), so
//   their OpenGL handles were freed into a dead context → null-read crash.
//   Fix: at the end of main() we explicitly destroy every Book (sf::Sprite),
//   then clear g_textureCache, while the window/GL context is still alive.
// =============================================================================

#define _CRT_SECURE_NO_WARNINGS

#include <SFML/Graphics.hpp>
#include <SFML/Audio.hpp>
#include <imgui.h>
#include <imgui-SFML.h>
#include <fpdfview.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")

// =============================================================================
// Constants
// =============================================================================
static constexpr float BOOK_SLOT_W = 58.f;
static constexpr float BOOK_SLOT_H = 168.f;
static constexpr int   SHELF_SLOT_COUNT = 12;
static constexpr float SHELF_PAD = 20.f;
static constexpr float SHELF_FLOOR_OFF = 10.f;

// Asset paths — resolved at runtime relative to the executable directory.
// Ship your Assets/ folder next to ReadingRoom.exe.
static std::string ASSET_FONT_ENCHANTED;
static std::string ASSET_FONT_FAITH;
static std::string ASSET_BTN;
static std::string ASSET_SHELF;
static std::string ASSET_BOOK;

static void initAssetPaths()
{
#ifdef NDEBUG
    // Release — resolve paths relative to the executable so the app works
    // on any machine. Ship Assets/ next to ReadingRoom.exe.
    wchar_t buf[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring ws(buf);
    size_t pos = ws.find_last_of(L"\\/");
    std::string dir;
    if (pos != std::wstring::npos)
    {
        std::wstring wd = ws.substr(0, pos + 1);
        dir.assign(wd.begin(), wd.end());
    }
    ASSET_FONT_ENCHANTED = dir + "Assets\\Fonts\\Enchanted Land.otf";
    ASSET_FONT_FAITH = dir + "Assets\\Fonts\\Faith Collapsing.ttf";
    ASSET_BTN = dir + "Assets\\Buttons\\button template_mainmenu.png";
    ASSET_SHELF = dir + "Assets\\images-sprites\\shelf_template_2.png";
    ASSET_BOOK = dir + "Assets\\Buttons\\booktemplate2.png";
#else
    // Debug — absolute paths on your dev machine (unchanged from original).
    ASSET_FONT_ENCHANTED = "D:/visual studio/source/repos/ReadingRoom/external/Assets/Fonts/Enchanted Land.otf";
    ASSET_FONT_FAITH = "D:/visual studio/source/repos/ReadingRoom/external/Assets/Fonts/Faith Collapsing.ttf";
    ASSET_BTN = "D:/visual studio/source/repos/ReadingRoom/external/Assets/Buttons/button template_mainmenu.png";
    ASSET_SHELF = "D:/visual studio/source/repos/ReadingRoom/external/Assets/images-sprites/shelf_template_2.png";
    ASSET_BOOK = "D:/visual studio/source/repos/ReadingRoom/external/Assets/buttons/booktemplate2.png";
#endif
}

// =============================================================================
// Inter-system event structs
// =============================================================================
struct BookId { size_t si = 0; size_t slot = 0; };

static bool   g_hasBookClick = false;
static BookId g_bookClick;

static bool   g_hasRightClick = false;
static BookId g_rightClickId;

struct PdfReport {
    BookId      id;
    int         lastPage = 0;
    float       duration = 0.f;
    std::string openedAt;
};
static bool      g_hasPdfReport = false;
static PdfReport g_pdfReport;

// =============================================================================
// Texture cache
// NOTE: clearTextureCache() must be called before the GL context is destroyed.
// =============================================================================
static std::unordered_map<std::string, sf::Texture> g_textureCache;

static const sf::Texture* getCachedTexture(const std::string& path)
{
    if (path.empty()) return nullptr;
    auto it = g_textureCache.find(path);
    if (it != g_textureCache.end()) return &it->second;
    sf::Texture tex;
    if (!tex.loadFromFile(path)) {
        std::cerr << "[Cache] Failed: " << path << "\n";
        return nullptr;
    }
    g_textureCache.emplace(path, std::move(tex));
    return &g_textureCache.at(path);
}

// Call this before the window/GL context is destroyed.
static void clearTextureCache() { g_textureCache.clear(); }

// =============================================================================
// Helpers
// =============================================================================
template<size_t N>
static void safeCopy(char(&dst)[N], const std::string& src)
{
    strncpy_s(dst, N, src.c_str(), _TRUNCATE);
}
template<size_t N>
static void safeCopy(char(&dst)[N], const char* src)
{
    strncpy_s(dst, N, src ? src : "", _TRUNCATE);
}

static std::string currentDateTime()
{
    time_t now = time(nullptr);
    struct tm t {}; localtime_s(&t, &now);
    char buf[32]; strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M", &t);
    return buf;
}

static std::string formatDuration(float seconds)
{
    int total = static_cast<int>(seconds);
    int h = total / 3600, m = (total % 3600) / 60, s = total % 60;
    char buf[64];
    if (h > 0) snprintf(buf, sizeof(buf), "%dh %dm", h, m);
    else if (m > 0) snprintf(buf, sizeof(buf), "%dm %ds", m, s);
    else            snprintf(buf, sizeof(buf), "%ds", s);
    return buf;
}

// =============================================================================
// WM_DROPFILES handler
// =============================================================================
static std::vector<std::string> g_droppedFiles;
static WNDPROC                  g_origWndProc = nullptr;

static LRESULT CALLBACK DropWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_DROPFILES)
    {
        HDROP hDrop = reinterpret_cast<HDROP>(wp);
        UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
        for (UINT i = 0; i < count; ++i)
        {
            UINT needed = DragQueryFileW(hDrop, i, nullptr, 0);
            std::wstring wbuf(needed + 1, L'\0');
            DragQueryFileW(hDrop, i, &wbuf[0], needed + 1);
            g_droppedFiles.emplace_back(wbuf.begin(), wbuf.end());
        }
        DragFinish(hDrop);
        return 0;
    }
    return CallWindowProcW(g_origWndProc, hwnd, msg, wp, lp);
}

static void enableDropOnWindow(sf::RenderWindow& window)
{
    HWND hwnd = window.getSystemHandle();
    DragAcceptFiles(hwnd, TRUE);
    g_origWndProc = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
            reinterpret_cast<LONG_PTR>(DropWndProc)));
}

// =============================================================================
// Button
// =============================================================================
class Button
{
public:
    Button(const sf::Texture& tex, const sf::Font& font,
        const std::string& label, sf::Vector2f pos,
        std::function<void()> cb, sf::Vector2f size = { 300.f, 100.f })
        : m_onClick(std::move(cb)), m_size(size)
    {
        m_sprite.setTexture(tex);
        sf::FloatRect b = m_sprite.getLocalBounds();
        m_scaleOrig = { size.x / b.width, size.y / b.height };
        m_scaleHover = { m_scaleOrig.x * 1.1f, m_scaleOrig.y * 1.1f };
        m_scaleCur = m_scaleOrig;
        m_sprite.setScale(m_scaleOrig);
        m_sprite.setOrigin(b.width * 0.5f, b.height * 0.5f);
        m_sprite.setPosition(pos);

        m_text.setFont(font);
        m_text.setString(label);
        m_text.setCharacterSize(static_cast<unsigned>(size.y / 2.5f));
        m_text.setFillColor(sf::Color::White);
        sf::FloatRect tb = m_text.getLocalBounds();
        m_text.setOrigin(tb.left + tb.width * 0.5f, tb.top + tb.height * 0.5f);
        m_text.setPosition(pos);
    }

    void setPosition(sf::Vector2f pos)
    {
        m_sprite.setPosition(pos);
        m_text.setPosition(pos);
    }

    void update(const sf::RenderWindow& win, float dt)
    {
        sf::Vector2f mouse = win.mapPixelToCoords(sf::Mouse::getPosition(win));
        bool hovered = m_sprite.getGlobalBounds().contains(mouse);
        bool pressed = sf::Mouse::isButtonPressed(sf::Mouse::Left);
        if (hovered && pressed && !m_wasPressed) m_onClick();
        m_wasPressed = pressed;

        sf::Vector2f target = hovered ? m_scaleHover : m_scaleOrig;
        constexpr float spd = 8.f;
        m_scaleCur.x += (target.x - m_scaleCur.x) * spd * dt;
        m_scaleCur.y += (target.y - m_scaleCur.y) * spd * dt;
        m_sprite.setScale(m_scaleCur);
        m_text.setPosition(m_sprite.getPosition());
        m_text.setScale(m_scaleCur.x / m_scaleOrig.x, m_scaleCur.y / m_scaleOrig.y);
    }

    void draw(sf::RenderWindow& win) { win.draw(m_sprite); win.draw(m_text); }
    sf::Vector2f getSize() const { return m_size; }

private:
    sf::Sprite            m_sprite;
    sf::Text              m_text;
    std::function<void()> m_onClick;
    sf::Vector2f          m_size;
    sf::Vector2f          m_scaleOrig, m_scaleHover, m_scaleCur;
    bool                  m_wasPressed = false;
};

// =============================================================================
// Book
// =============================================================================
class Book
{
public:
    Book(const sf::Texture* tex,
        sf::Vector2f  size,
        sf::Color     color = sf::Color::White,
        std::string   title = {},
        std::string   authors = {},
        std::string   genre = {},
        std::string   objective = {},
        std::string   year = {},
        std::string   publisher = {},
        int           pages = 0,
        std::string   synopsis = {},
        std::string   coverPath = {},
        std::string   pdfPath = {},
        int           lastPage = 0,
        std::string   lastOpened = {},
        float         totalReadTime = 0.f)
        : m_tex(tex), m_color(color),
        m_title(std::move(title)), m_authors(std::move(authors)),
        m_genre(std::move(genre)), m_objective(std::move(objective)),
        m_year(std::move(year)), m_publisher(std::move(publisher)),
        m_pages(pages), m_synopsis(std::move(synopsis)),
        m_coverPath(std::move(coverPath)), m_pdfPath(std::move(pdfPath)),
        m_lastPage(lastPage), m_lastOpened(std::move(lastOpened)),
        m_totalReadTime(totalReadTime)
    {
        m_sprite.setTexture(*tex);
        sf::FloatRect b = m_sprite.getLocalBounds();
        m_sprite.setScale(size.x / b.width, size.y / b.height);
        m_sprite.setOrigin(b.width * 0.5f, b.height * 0.5f);
        m_sprite.setColor(color);
    }

    void          setPosition(sf::Vector2f p) { m_sprite.setPosition(p); }
    sf::Vector2f  getPosition()  const { return m_sprite.getPosition(); }
    sf::FloatRect getBounds()    const { return m_sprite.getGlobalBounds(); }

    const sf::Texture* getTexture()      const { return m_tex; }
    sf::Color          getColor()        const { return m_color; }
    const std::string& getTitle()        const { return m_title; }
    const std::string& getAuthors()      const { return m_authors; }
    const std::string& getGenre()        const { return m_genre; }
    const std::string& getObjective()    const { return m_objective; }
    const std::string& getYear()         const { return m_year; }
    const std::string& getPublisher()    const { return m_publisher; }
    int                getPages()        const { return m_pages; }
    const std::string& getSynopsis()     const { return m_synopsis; }
    const std::string& getCoverPath()    const { return m_coverPath; }
    const std::string& getPdfPath()      const { return m_pdfPath; }
    int                getLastPage()      const { return m_lastPage; }
    const std::string& getLastOpened()    const { return m_lastOpened; }
    float              getTotalReadTime() const { return m_totalReadTime; }

    void setLastPage(int p) { m_lastPage = p; }
    void setLastOpened(std::string s) { m_lastOpened = std::move(s); }
    void addReadTime(float dt) { m_totalReadTime += dt; }

    const sf::Texture* getCoverTexture() const { return getCachedTexture(m_coverPath); }

    void setDimmed(bool dim)
    {
        sf::Color c = m_color;
        if (dim) c.a = 45;
        m_sprite.setColor(c);
    }

    void draw(sf::RenderWindow& win) { win.draw(m_sprite); }

private:
    sf::Sprite         m_sprite;
    const sf::Texture* m_tex;
    sf::Color          m_color;
    std::string        m_title, m_authors, m_genre, m_objective;
    std::string        m_year, m_publisher, m_synopsis;
    std::string        m_coverPath, m_pdfPath;
    int                m_pages = 0;
    int                m_lastPage = 0;
    std::string        m_lastOpened;
    float              m_totalReadTime = 0.f;
};

// =============================================================================
// Search helper
// =============================================================================
static bool bookMatchesSearch(const Book* b, const std::string& query)
{
    if (query.empty()) return true;
    auto lc = [](std::string s) {
        for (char& c : s)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
        };
    std::string q = lc(query);
    auto has = [&](const std::string& s) { return lc(s).find(q) != std::string::npos; };
    return has(b->getTitle()) || has(b->getAuthors()) || has(b->getGenre()) ||
        has(b->getObjective()) || has(b->getYear()) || has(b->getPublisher()) ||
        has(b->getSynopsis()) ||
        (b->getPages() > 0 && has(std::to_string(b->getPages())));
}

// =============================================================================
// Shelf
// =============================================================================
class Shelf
{
public:
    struct Slot {
        sf::Vector2f          center;
        sf::Vector2f          size;
        std::unique_ptr<Book> book;
        bool isEmpty() const { return book == nullptr; }
    };

    Shelf(const sf::Texture& tex, float width) : m_width(width)
    {
        m_sprite.setTexture(tex);
        sf::FloatRect b = m_sprite.getLocalBounds();
        float sc = width / b.width;
        m_sprite.setScale(sc, sc);
        m_height = b.height * sc;
        initSlots();
    }

    void setPosition(float x, float y)
    {
        m_sprite.setPosition(x, y);
        refreshSlotPositions();
    }

    float              getHeight()   const { return m_height; }
    sf::Vector2f       getPosition() const { return m_sprite.getPosition(); }
    std::vector<Slot>& getSlots() { return m_slots; }

    void addBook(const Book& tmpl, const sf::Texture& bookTex)
    {
        for (auto& slot : m_slots)
        {
            if (!slot.isEmpty()) continue;
            slot.book = std::make_unique<Book>(
                &bookTex, slot.size,
                tmpl.getColor(),
                tmpl.getTitle(), tmpl.getAuthors(), tmpl.getGenre(),
                tmpl.getObjective(), tmpl.getYear(), tmpl.getPublisher(),
                tmpl.getPages(), tmpl.getSynopsis(),
                tmpl.getCoverPath(), tmpl.getPdfPath(),
                tmpl.getLastPage(), tmpl.getLastOpened(), tmpl.getTotalReadTime());
            slot.book->setPosition(slot.center);
            return;
        }
    }

    void draw(sf::RenderWindow& win)
    {
        win.draw(m_sprite);
        for (auto& s : m_slots)
            if (!s.isEmpty()) s.book->draw(win);
    }

private:
    void initSlots()
    {
        m_slots.clear();
        m_slots.resize(SHELF_SLOT_COUNT);
        for (auto& s : m_slots) s.size = { BOOK_SLOT_W, BOOK_SLOT_H };
    }

    void refreshSlotPositions()
    {
        sf::FloatRect b = m_sprite.getGlobalBounds();
        float spacing = (b.width - SHELF_PAD * 2.f) / static_cast<float>(SHELF_SLOT_COUNT);
        for (int i = 0; i < SHELF_SLOT_COUNT; ++i)
        {
            m_slots[i].size = { BOOK_SLOT_W, BOOK_SLOT_H };
            m_slots[i].center = {
                b.left + SHELF_PAD + spacing * static_cast<float>(i) + spacing * 0.5f,
                b.top + b.height - BOOK_SLOT_H * 0.5f - SHELF_FLOOR_OFF
            };
            if (!m_slots[i].isEmpty())
                m_slots[i].book->setPosition(m_slots[i].center);
        }
    }

    sf::Sprite        m_sprite;
    float             m_width, m_height = 0.f;
    std::vector<Slot> m_slots;
};

// =============================================================================
// AmbientAudioPlayer
// =============================================================================
class AmbientAudioPlayer
{
public:
    AmbientAudioPlayer() { loadFromFile(); }
    ~AmbientAudioPlayer() { m_music.stop(); }

    void update()
    {
        if (!m_playing || m_songs.empty()) return;
        if (m_music.getStatus() == sf::Music::Stopped)
            playIndex(m_currentIdx);
    }

    void addSong(const std::string& path)
    {
        if (path.empty()) return;
        m_songs.push_back(path);
        saveToFile();
        if (m_songs.size() == 1 && m_playing) playIndex(0);
    }

    void removeSong(size_t idx)
    {
        if (idx >= m_songs.size()) return;
        bool wasCurrentOrAfter = (idx <= m_currentIdx);
        m_songs.erase(m_songs.begin() + static_cast<ptrdiff_t>(idx));
        if (m_songs.empty())
        {
            m_music.stop();
            m_currentIdx = 0;
        }
        else
        {
            if (wasCurrentOrAfter)
            {
                m_currentIdx = (m_currentIdx > 0) ? m_currentIdx - 1 : 0;
                if (m_playing) playIndex(m_currentIdx);
            }
        }
        saveToFile();
    }

    void play()
    {
        m_playing = true;
        if (!m_songs.empty()) playIndex(m_currentIdx);
    }

    void pause()
    {
        m_playing = false;
        m_music.pause();
    }

    void next()
    {
        if (m_songs.empty()) return;
        m_currentIdx = (m_currentIdx + 1) % m_songs.size();
        if (m_playing) playIndex(m_currentIdx);
    }

    void prev()
    {
        if (m_songs.empty()) return;
        m_currentIdx = (m_currentIdx == 0) ? m_songs.size() - 1 : m_currentIdx - 1;
        if (m_playing) playIndex(m_currentIdx);
    }

    void setVolume(float v)
    {
        m_volume = std::clamp(v, 0.f, 100.f);
        m_music.setVolume(m_volume);
    }

    float                            getVolume()     const { return m_volume; }
    bool                             isPlaying()     const { return m_playing && m_music.getStatus() == sf::Music::Playing; }
    size_t                           getCurrentIdx() const { return m_currentIdx; }
    const std::vector<std::string>& getSongs()      const { return m_songs; }

    static std::string displayName(const std::string& path)
    {
        size_t pos = path.find_last_of("/\\");
        return (pos == std::string::npos) ? path : path.substr(pos + 1);
    }

private:
    void playIndex(size_t idx)
    {
        if (m_songs.empty()) return;
        idx = idx % m_songs.size();
        m_currentIdx = idx;
        m_music.stop();
        if (!m_music.openFromFile(m_songs[idx]))
        {
            std::cerr << "[Audio] Failed to open: " << m_songs[idx] << "\n";
            return;
        }
        m_music.setLoop(true);
        m_music.setVolume(m_volume);
        m_music.play();
        std::cerr << "[Audio] Playing: " << m_songs[idx] << "\n";
    }

    static void writeStr(std::ofstream& f, const std::string& s)
    {
        size_t len = s.size();
        f.write(reinterpret_cast<const char*>(&len), sizeof(len));
        f.write(s.data(), static_cast<std::streamsize>(len));
    }
    static std::string readStr(std::ifstream& f)
    {
        size_t len = 0;
        f.read(reinterpret_cast<char*>(&len), sizeof(len));
        if (!f.good() || len > 4096u) { f.setstate(std::ios::failbit); return {}; }
        std::string s(len, '\0');
        f.read(&s[0], static_cast<std::streamsize>(len));
        return s;
    }

    void saveToFile()
    {
        std::ofstream f("audio.dat", std::ios::binary);
        if (!f) { std::cerr << "[Audio] Cannot write audio.dat\n"; return; }
        int ver = 1;
        f.write(reinterpret_cast<const char*>(&ver), sizeof(ver));
        f.write(reinterpret_cast<const char*>(&m_volume), sizeof(m_volume));
        size_t n = m_songs.size();
        f.write(reinterpret_cast<const char*>(&n), sizeof(n));
        for (auto& s : m_songs) writeStr(f, s);
    }

    void loadFromFile()
    {
        std::ifstream f("audio.dat", std::ios::binary);
        if (!f) return;
        int ver = 0;
        f.read(reinterpret_cast<char*>(&ver), sizeof(ver));
        if (!f.good() || ver != 1) return;
        f.read(reinterpret_cast<char*>(&m_volume), sizeof(m_volume));
        size_t n = 0;
        f.read(reinterpret_cast<char*>(&n), sizeof(n));
        if (!f.good() || n > 1000u) return;
        for (size_t i = 0; i < n; ++i)
        {
            std::string s = readStr(f);
            if (!f.good()) break;
            if (!s.empty()) m_songs.push_back(s);
        }
        std::cerr << "[Audio] Loaded " << m_songs.size() << " songs.\n";
    }

    sf::Music                m_music;
    std::vector<std::string> m_songs;
    size_t                   m_currentIdx = 0;
    float                    m_volume = 50.f;
    bool                     m_playing = false;
};

// =============================================================================
// PdfViewer
// =============================================================================
class PdfViewer
{
public:
    bool isOpen() const { return m_open; }

    void open(const std::string& path, BookId id, int resumePage = 0)
    {
        close();
        if (path.empty()) { std::cerr << "[PDF] Empty path.\n"; return; }

        m_doc = FPDF_LoadDocument(path.c_str(), nullptr);
        if (!m_doc) { std::cerr << "[PDF] Load failed: " << path << "\n"; return; }

        m_totalPages = FPDF_GetPageCount(m_doc);
        m_id = id;
        m_zoom = 1.f;
        m_open = true;
        m_openedAt = currentDateTime();
        m_clock.restart();

        m_page = (resumePage > 0 && resumePage < m_totalPages) ? resumePage : 0;
        m_jumpPage = m_page + 1;
        m_resumed = (m_page > 0);

        std::cerr << "[PDF] Opened \"" << path << "\" (" << m_totalPages << " pages)"
            << (m_resumed ? " — resumed p." + std::to_string(m_page + 1) : "") << "\n";
        renderPage();
    }

    void close()
    {
        if (m_doc)
        {
            g_hasPdfReport = true;
            g_pdfReport.id = m_id;
            g_pdfReport.lastPage = m_page;
            g_pdfReport.duration = m_clock.getElapsedTime().asSeconds();
            g_pdfReport.openedAt = m_openedAt;
            std::cerr << "[PDF] Session " << g_pdfReport.duration
                << "s, last page " << m_page + 1 << "\n";
            FPDF_CloseDocument(m_doc);
            m_doc = nullptr;
        }
        m_open = false;
    }

    void drawSFML(sf::RenderWindow& win)
    {
        if (!m_open) return;
        const float W = static_cast<float>(win.getSize().x);
        const float H = static_cast<float>(win.getSize().y);

        sf::RectangleShape bg({ W, H });
        bg.setFillColor(sf::Color(0, 0, 0, 210));
        win.draw(bg);

        if (m_tex.getSize().x == 0) return;

        const float BAR_H = 70.f;
        const float MARGIN = W * 0.04f;
        const float maxW = W - MARGIN * 2.f;
        const float maxH = H - BAR_H - 60.f;
        const float texW = static_cast<float>(m_tex.getSize().x);
        const float texH = static_cast<float>(m_tex.getSize().y);
        const float scale = std::min(maxW / texW, maxH / texH) * m_zoom;
        const float dispW = texW * scale;
        const float dispH = texH * scale;
        const float px = (W - dispW) * 0.5f;
        const float py = (H - BAR_H - dispH) * 0.5f;

        sf::RectangleShape pageBg({ dispW, dispH });
        pageBg.setPosition(px, py);
        pageBg.setFillColor(sf::Color::White);
        win.draw(pageBg);

        sf::Sprite spr(m_tex);
        spr.setScale(scale, scale);
        spr.setPosition(px, py);
        win.draw(spr);
    }

    void drawImGui(float W, float H,
        const ImVec4& cWinBg, const ImVec4& cText,
        const ImVec4& cBtn, const ImVec4& cBtnHov,
        const ImVec4& cBtnAct, const ImVec4& cFrBg,
        ImFont* font)
    {
        if (!m_open) return;
        const float BAR_H = 70.f;

        ImGui::PushStyleColor(ImGuiCol_WindowBg, { cWinBg.x, cWinBg.y, cWinBg.z, 0.97f });
        ImGui::PushStyleColor(ImGuiCol_Text, cText);
        ImGui::PushStyleColor(ImGuiCol_Button, cBtn);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, cBtnHov);
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, cBtnAct);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, cFrBg);
        ImGui::PushStyleColor(ImGuiCol_Border, { 0.40f, 0.22f, 0.08f, 0.8f });
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 16.f, 14.f });
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.f);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, { 10.f, 6.f });
        if (font) ImGui::PushFont(font);

        ImGui::SetNextWindowPos({ 0.f, H - BAR_H }, ImGuiCond_Always);
        ImGui::SetNextWindowSize({ W, BAR_H }, ImGuiCond_Always);
        ImGui::Begin("##pdfbar", nullptr,
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoBringToFrontOnFocus);

        if (ImGui::Button("X  Close", { 100.f, 0.f })) close();

        if (m_resumed)
        {
            ImGui::SameLine(0.f, 28.f);
            ImGui::PushStyleColor(ImGuiCol_Text, { 0.95f, 0.80f, 0.35f, 1.f });
            ImGui::Text("Resumed p.%d", m_page + 1);
            ImGui::PopStyleColor();
            ImGui::SameLine(0.f, 8.f);
            if (ImGui::SmallButton("Go to start"))
            {
                m_page = 0; m_jumpPage = 1; m_resumed = false; renderPage();
            }
            ImGui::SameLine(0.f, 28.f);
        }
        else { ImGui::SameLine(0.f, 30.f); }

        bool canPrev = (m_page > 0);
        if (!canPrev) ImGui::BeginDisabled();
        if (ImGui::Button("< Prev", { 80.f, 0.f }))
        {
            --m_page; renderPage(); m_jumpPage = m_page + 1; m_resumed = false;
        }
        if (!canPrev) ImGui::EndDisabled();

        ImGui::SameLine(0.f, 10.f);
        ImGui::Text("Page");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(56.f);
        if (ImGui::InputInt("##pgjump", &m_jumpPage, 0, 0,
            ImGuiInputTextFlags_EnterReturnsTrue))
        {
            m_jumpPage = std::clamp(m_jumpPage, 1, m_totalPages);
            int target = m_jumpPage - 1;
            if (target != m_page) { m_page = target; renderPage(); m_resumed = false; }
        }
        ImGui::SameLine();
        ImGui::Text("/ %d", m_totalPages);

        ImGui::SameLine(0.f, 10.f);
        bool canNext = (m_page < m_totalPages - 1);
        if (!canNext) ImGui::BeginDisabled();
        if (ImGui::Button("Next >", { 80.f, 0.f }))
        {
            ++m_page; renderPage(); m_jumpPage = m_page + 1; m_resumed = false;
        }
        if (!canNext) ImGui::EndDisabled();

        ImGui::SameLine(0.f, 40.f);

        bool canZoomOut = (m_zoom > 0.25f + 0.01f);
        if (!canZoomOut) ImGui::BeginDisabled();
        if (ImGui::Button("- Zoom", { 80.f, 0.f }))
            m_zoom = std::max(0.25f, m_zoom - 0.25f);
        if (!canZoomOut) ImGui::EndDisabled();

        ImGui::SameLine(0.f, 6.f);
        ImGui::Text("%.0f%%", m_zoom * 100.f);
        ImGui::SameLine(0.f, 6.f);

        bool canZoomIn = (m_zoom < 4.f - 0.01f);
        if (!canZoomIn) ImGui::BeginDisabled();
        if (ImGui::Button("Zoom +", { 80.f, 0.f }))
            m_zoom = std::min(4.f, m_zoom + 0.25f);
        if (!canZoomIn) ImGui::EndDisabled();

        ImGui::SameLine(0.f, 20.f);
        if (ImGui::Button("Fit", { 50.f, 0.f })) m_zoom = 1.f;
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Reset zoom to fit page on screen");

        ImGui::End();
        if (font) ImGui::PopFont();
        ImGui::PopStyleVar(3);
        ImGui::PopStyleColor(7);
    }

private:
    void renderPage()
    {
        if (!m_doc) return;
        FPDF_PAGE page = FPDF_LoadPage(m_doc, m_page);
        if (!page) { std::cerr << "[PDF] Page load failed: " << m_page << "\n"; return; }

        const float BASE_SCALE = 2.0f;
        int w = std::clamp(static_cast<int>(FPDF_GetPageWidth(page) * BASE_SCALE), 1, 4096);
        int h = std::clamp(static_cast<int>(FPDF_GetPageHeight(page) * BASE_SCALE), 1, 4096);

        std::vector<uint8_t> buf(static_cast<size_t>(w) * h * 4, 255);
        FPDF_BITMAP bmp = FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGRA, buf.data(), w * 4);
        FPDFBitmap_FillRect(bmp, 0, 0, w, h, 0xFFFFFFFF);
        FPDF_RenderPageBitmap(bmp, page, 0, 0, w, h, 0, 0);
        FPDFBitmap_Destroy(bmp);
        FPDF_ClosePage(page);

        // PDFium BGRA → SFML RGBA
        for (int i = 0; i < w * h; ++i)
            std::swap(buf[static_cast<size_t>(i) * 4 + 0],
                buf[static_cast<size_t>(i) * 4 + 2]);

        m_tex.create(static_cast<unsigned>(w), static_cast<unsigned>(h));
        m_tex.update(buf.data());
        m_tex.setSmooth(true);
        std::cerr << "[PDF] Rendered p." << m_page + 1 << "/" << m_totalPages
            << " at " << w << "x" << h << "\n";
    }

    FPDF_DOCUMENT m_doc = nullptr;
    sf::Texture   m_tex;
    sf::Clock     m_clock;
    BookId        m_id;
    std::string   m_openedAt;
    int           m_page = 0;
    int           m_totalPages = 0;
    float         m_zoom = 1.f;
    int           m_jumpPage = 1;
    bool          m_open = false;
    bool          m_resumed = false;
};

// =============================================================================
// ShelfManager
// =============================================================================
class ShelfManager
{
public:
    ShelfManager(sf::RenderWindow& win,
        const sf::Texture& shelfTex,
        const sf::Texture& bookTex,
        float width, float spacing = 60.f)
        : m_win(win), m_shelfTex(shelfTex), m_bookTex(bookTex),
        m_width(width), m_spacing(spacing)
    {
        m_view = m_win.getDefaultView();
        loadFromFile();
        if (m_shelves.empty()) m_shelves.emplace_back(m_shelfTex, m_width);
        recalcLayout();
    }

    void addShelf()
    {
        if (m_drag.active) return;
        m_shelves.emplace_back(m_shelfTex, m_width);
        recalcLayout();
        saveToFile();
    }

    void removeLastEmptyShelf()
    {
        if (m_drag.active || m_shelves.empty()) return;
        bool anyBook = false;
        for (auto& s : m_shelves.back().getSlots())
            if (!s.isEmpty()) { anyBook = true; break; }
        if (!anyBook) m_shelves.pop_back();
        recalcLayout();
        saveToFile();
    }

    void removeLastBook()
    {
        for (int si = static_cast<int>(m_shelves.size()) - 1; si >= 0; --si)
        {
            auto& slots = m_shelves[si].getSlots();
            for (int i = static_cast<int>(slots.size()) - 1; i >= 0; --i)
            {
                if (!slots[i].isEmpty()) { slots[i].book.reset(); saveToFile(); return; }
            }
        }
    }

    void replaceBook(size_t si, size_t slot, std::unique_ptr<Book> newBook)
    {
        if (si >= m_shelves.size()) return;
        auto& slots = m_shelves[si].getSlots();
        if (slot >= slots.size()) return;
        newBook->setPosition(slots[slot].center);
        slots[slot].book = std::move(newBook);
        saveToFile();
    }

    void handleScroll(float delta, float extraWorldH = 0.f)
    {
        float screenH = static_cast<float>(m_win.getSize().y);
        float maxScroll = std::max(0.f, getLastShelfBottom() + extraWorldH - screenH);
        m_scrollOff -= delta * 40.f;
        m_scrollOff = std::max(0.f, std::min(m_scrollOff, maxScroll));
        m_view.setCenter(m_win.getSize().x * 0.5f, screenH * 0.5f + m_scrollOff);
    }

    void update()
    {
        m_win.setView(m_view);
        updateDrag();
        m_win.setView(m_win.getDefaultView());
    }

    void draw()
    {
        m_win.setView(m_view);
        for (auto& sh : m_shelves) sh.draw(m_win);
        if (m_drag.active && m_drag.book) m_drag.book->draw(m_win);
        m_win.setView(m_win.getDefaultView());
    }

    std::vector<Shelf>& getShelves() { return m_shelves; }
    const sf::Texture& getBookTexture()   const { return m_bookTex; }
    void                save() { saveToFile(); }

    float getLastShelfBottom() const
    {
        if (m_shelves.empty()) return 200.f;
        return m_shelves.back().getPosition().y + m_shelves.back().getHeight();
    }

    float worldToScreenY(float wy) const { return wy - m_scrollOff; }
    float getCenterX()             const { return m_win.getSize().x * 0.5f; }
    float getShelfWidth()          const { return m_width; }

    const Book* getHoveredBook(sf::Vector2f screenMouse) const
    {
        if (ImGui::GetIO().WantCaptureMouse) return nullptr;
        sf::Vector2f wm = { screenMouse.x, screenMouse.y + m_scrollOff };
        for (const auto& sh : m_shelves)
            for (const auto& slot : const_cast<Shelf&>(sh).getSlots())
                if (!slot.isEmpty() && slot.book->getBounds().contains(wm))
                    return slot.book.get();
        return nullptr;
    }

    void applySearch(const std::string& q)
    {
        bool has = !q.empty();
        for (auto& sh : m_shelves)
            for (auto& slot : sh.getSlots())
                if (!slot.isEmpty())
                    slot.book->setDimmed(has && !bookMatchesSearch(slot.book.get(), q));
    }

    void sortBooks(int field, bool asc)
    {
        if (field == 0) return;
        std::vector<Shelf::Slot*>          allSlots;
        std::vector<std::unique_ptr<Book>> books;
        std::vector<size_t>                idx;

        for (auto& sh : m_shelves)
            for (auto& slot : sh.getSlots())
                allSlots.push_back(&slot);

        for (size_t i = 0; i < allSlots.size(); ++i)
            if (!allSlots[i]->isEmpty())
            {
                books.push_back(std::move(allSlots[i]->book));
                idx.push_back(i);
            }

        auto toHue = [](sf::Color c) -> float {
            float r = c.r / 255.f, g = c.g / 255.f, b = c.b / 255.f;
            float mx = std::max({ r,g,b }), mn = std::min({ r,g,b }), d = mx - mn;
            if (d < 1e-5f) return 0.f;
            float h = 0.f;
            if (mx == r) h = (g - b) / d + (g < b ? 6.f : 0.f);
            else if (mx == g) h = (b - r) / d + 2.f;
            else              h = (r - g) / d + 4.f;
            return h / 6.f;
            };

        std::stable_sort(books.begin(), books.end(),
            [&](const std::unique_ptr<Book>& a, const std::unique_ptr<Book>& bv) {
                bool less = false;
                switch (field) {
                case 1: less = a->getTitle() < bv->getTitle();     break;
                case 2: less = a->getAuthors() < bv->getAuthors();   break;
                case 3: less = a->getYear() < bv->getYear();      break;
                case 4: less = a->getGenre() < bv->getGenre();     break;
                case 5: less = a->getPublisher() < bv->getPublisher(); break;
                case 6: less = a->getObjective() < bv->getObjective(); break;
                case 7: less = toHue(a->getColor()) < toHue(bv->getColor()); break;
                default: break;
                }
                return asc ? less : !less;
            });

        for (size_t i = 0; i < idx.size(); ++i)
        {
            allSlots[idx[i]]->book = std::move(books[i]);
            allSlots[idx[i]]->book->setPosition(allSlots[idx[i]]->center);
        }
        saveToFile();
    }

    // ── FIX: explicitly destroy all Book objects while GL is still alive.
    // Call this at the end of main(), before clearTextureCache() and
    // before ImGui::SFML::Shutdown() / window.close().
    void destroyAllBooks()
    {
        for (auto& sh : m_shelves)
            for (auto& slot : sh.getSlots())
                slot.book.reset();
    }

private:
    // ── Drag ─────────────────────────────────────────────────────────────────
    struct DragState {
        bool                  active = false;
        std::unique_ptr<Book> book;
        size_t                shelfIdx = 0;
        size_t                slotIdx = 0;
        sf::Vector2f          offset;
        sf::Vector2f          pickPos;
    } m_drag;

    bool m_rightWasPressed = false;

    void restoreDragToOrigin()
    {
        auto& orig = m_shelves[m_drag.shelfIdx].getSlots()[m_drag.slotIdx];
        orig.book = std::move(m_drag.book);
        orig.book->setPosition(orig.center);
        m_drag.active = false;
    }

    void updateDrag()
    {
        if (ImGui::GetIO().WantCaptureMouse)
        {
            if (m_drag.active) restoreDragToOrigin();
            return;
        }

        sf::Vector2f mouse = m_win.mapPixelToCoords(sf::Mouse::getPosition(m_win));

        // Right-click → emit once per press
        bool rPressed = sf::Mouse::isButtonPressed(sf::Mouse::Right);
        if (rPressed && !m_rightWasPressed && !m_drag.active)
        {
            for (size_t si = 0; si < m_shelves.size(); ++si)
            {
                auto& slots = m_shelves[si].getSlots();
                for (size_t i = 0; i < slots.size(); ++i)
                {
                    if (!slots[i].isEmpty() && slots[i].book->getBounds().contains(mouse))
                    {
                        g_hasRightClick = true;
                        g_rightClickId = { si, i };
                        goto rightClickDone;
                    }
                }
            }
        rightClickDone:;
        }
        m_rightWasPressed = rPressed;

        // Start drag
        if (!m_drag.active && sf::Mouse::isButtonPressed(sf::Mouse::Left))
        {
            for (size_t si = 0; si < m_shelves.size() && !m_drag.active; ++si)
            {
                auto& slots = m_shelves[si].getSlots();
                for (size_t i = 0; i < slots.size(); ++i)
                {
                    if (!slots[i].isEmpty() && slots[i].book->getBounds().contains(mouse))
                    {
                        m_drag.active = true;
                        m_drag.shelfIdx = si;
                        m_drag.slotIdx = i;
                        m_drag.offset = slots[i].book->getPosition() - mouse;
                        m_drag.pickPos = mouse;
                        m_drag.book = std::move(slots[i].book);
                        break;
                    }
                }
            }
        }

        if (m_drag.active && sf::Mouse::isButtonPressed(sf::Mouse::Left))
            m_drag.book->setPosition(mouse + m_drag.offset);

        // Release
        if (m_drag.active && !sf::Mouse::isButtonPressed(sf::Mouse::Left))
        {
            float dist = std::hypot(mouse.x - m_drag.pickPos.x,
                mouse.y - m_drag.pickPos.y);

            if (dist < 15.f)    // treat as click
            {
                size_t clickedSi = m_drag.shelfIdx;
                size_t clickedSlot = m_drag.slotIdx;
                auto& orig = m_shelves[clickedSi].getSlots()[clickedSlot];
                orig.book = std::move(m_drag.book);
                orig.book->setPosition(orig.center);
                m_drag.active = false;

                g_hasBookClick = true;
                g_bookClick = { clickedSi, clickedSlot };
                saveToFile();
                return;
            }

            // Snap to nearest slot
            size_t bestSi = 0, bestI = 0;
            float  bestD = 1e9f;
            for (size_t si = 0; si < m_shelves.size(); ++si)
            {
                auto& slots = m_shelves[si].getSlots();
                for (size_t i = 0; i < slots.size(); ++i)
                {
                    float d = std::hypot(
                        slots[i].center.x - m_drag.book->getPosition().x,
                        slots[i].center.y - m_drag.book->getPosition().y);
                    if (d < bestD) { bestD = d; bestSi = si; bestI = i; }
                }
            }

            constexpr float SNAP_R = 250.f;
            if (bestD > SNAP_R)
            {
                restoreDragToOrigin();
            }
            else
            {
                auto& dest = m_shelves[bestSi].getSlots()[bestI];
                auto& orig = m_shelves[m_drag.shelfIdx].getSlots()[m_drag.slotIdx];
                if (dest.isEmpty())
                {
                    dest.book = std::move(m_drag.book);
                    dest.book->setPosition(dest.center);
                }
                else
                {
                    std::swap(dest.book, m_drag.book);
                    dest.book->setPosition(dest.center);
                    orig.book = std::move(m_drag.book);
                    orig.book->setPosition(orig.center);
                }
                m_drag.active = false;
            }
            saveToFile();
        }
    }

    // ── Layout ────────────────────────────────────────────────────────────────
    void recalcLayout()
    {
        if (m_shelves.empty()) return;
        float x = (m_win.getSize().x - m_width) * 0.5f;
        float y = 150.f;
        for (auto& sh : m_shelves)
        {
            sh.setPosition(x, y);
            y += sh.getHeight() + m_spacing;
        }
    }

    // ── Serialisation (version 5) ─────────────────────────────────────────────
    static void writeStr(std::ofstream& f, const std::string& s)
    {
        size_t len = s.size();
        f.write(reinterpret_cast<const char*>(&len), sizeof(len));
        f.write(s.data(), static_cast<std::streamsize>(len));
    }

    static std::string readStr(std::ifstream& f)
    {
        size_t len = 0;
        f.read(reinterpret_cast<char*>(&len), sizeof(len));
        if (!f.good() || len > 65536u) { f.setstate(std::ios::failbit); return {}; }
        std::string s(len, '\0');
        f.read(&s[0], static_cast<std::streamsize>(len));
        if (!f.good()) { f.setstate(std::ios::failbit); return {}; }
        return s;
    }

    void saveToFile()
    {
        std::ofstream f("books.dat", std::ios::binary);
        if (!f) { std::cerr << "[Save] Cannot open books.dat\n"; return; }

        int    ver = 5;
        size_t n = m_shelves.size();
        f.write(reinterpret_cast<const char*>(&ver), sizeof(ver));
        f.write(reinterpret_cast<const char*>(&n), sizeof(n));

        for (auto& sh : m_shelves)
        {
            for (auto& slot : sh.getSlots())
            {
                bool has = !slot.isEmpty();
                f.write(reinterpret_cast<const char*>(&has), sizeof(has));
                if (!has) continue;

                sf::Color c = slot.book->getColor();
                f.write(reinterpret_cast<const char*>(&c.r), 1);
                f.write(reinterpret_cast<const char*>(&c.g), 1);
                f.write(reinterpret_cast<const char*>(&c.b), 1);
                f.write(reinterpret_cast<const char*>(&c.a), 1);

                writeStr(f, slot.book->getTitle());
                writeStr(f, slot.book->getAuthors());
                writeStr(f, slot.book->getGenre());
                writeStr(f, slot.book->getObjective());
                writeStr(f, slot.book->getYear());
                writeStr(f, slot.book->getPublisher());
                int pg = slot.book->getPages();
                f.write(reinterpret_cast<const char*>(&pg), sizeof(pg));
                writeStr(f, slot.book->getSynopsis());
                writeStr(f, slot.book->getCoverPath());
                writeStr(f, slot.book->getPdfPath());

                int   lp = slot.book->getLastPage();
                float trt = slot.book->getTotalReadTime();
                f.write(reinterpret_cast<const char*>(&lp), sizeof(lp));
                writeStr(f, slot.book->getLastOpened());
                f.write(reinterpret_cast<const char*>(&trt), sizeof(trt));
            }
        }
    }

    void loadFromFile()
    {
        std::ifstream f("books.dat", std::ios::binary);
        if (!f) return;

        int ver = 0;
        f.read(reinterpret_cast<char*>(&ver), sizeof(ver));
        if (!f.good() || (ver != 4 && ver != 5))
        {
            std::cerr << "[Load] Unsupported save version " << ver << " -- resetting.\n";
            f.close(); std::remove("books.dat"); return;
        }

        size_t n = 0;
        f.read(reinterpret_cast<char*>(&n), sizeof(n));
        if (!f.good() || n > 1000u) { f.close(); std::remove("books.dat"); return; }

        bool corrupt = false;
        for (size_t s = 0; s < n && !corrupt; ++s)
        {
            m_shelves.emplace_back(m_shelfTex, m_width);
            for (auto& slot : m_shelves.back().getSlots())
            {
                bool has = false;
                f.read(reinterpret_cast<char*>(&has), sizeof(has));
                if (!f.good()) { corrupt = true; break; }
                if (!has) continue;

                sf::Uint8 r = 0, g = 0, b = 0, a = 255;
                f.read(reinterpret_cast<char*>(&r), 1);
                f.read(reinterpret_cast<char*>(&g), 1);
                f.read(reinterpret_cast<char*>(&b), 1);
                f.read(reinterpret_cast<char*>(&a), 1);
                if (!f.good()) { corrupt = true; break; }

                std::string title = readStr(f);
                std::string authors = readStr(f);
                std::string genre = readStr(f);
                std::string objective = readStr(f);
                std::string year = readStr(f);
                std::string publisher = readStr(f);
                int pages = 0;
                f.read(reinterpret_cast<char*>(&pages), sizeof(pages));
                if (!f.good()) { corrupt = true; break; }
                std::string synopsis = readStr(f);
                std::string coverPath = readStr(f);
                std::string pdfPath = readStr(f);
                if (!f.good() && !f.eof()) { corrupt = true; break; }

                int         lastPage = 0;
                std::string lastOpened;
                float       totalReadTime = 0.f;
                if (ver == 5)
                {
                    f.read(reinterpret_cast<char*>(&lastPage), sizeof(lastPage));
                    if (!f.good()) { corrupt = true; break; }
                    lastOpened = readStr(f);
                    f.read(reinterpret_cast<char*>(&totalReadTime), sizeof(totalReadTime));
                    if (!f.good() && !f.eof()) { corrupt = true; break; }
                }

                slot.book = std::make_unique<Book>(
                    &m_bookTex, sf::Vector2f{ BOOK_SLOT_W, BOOK_SLOT_H },
                    sf::Color(r, g, b, a),
                    title, authors, genre, objective,
                    year, publisher, pages, synopsis,
                    coverPath, pdfPath,
                    lastPage, lastOpened, totalReadTime);
                slot.book->setPosition(slot.center);
            }
        }

        if (corrupt)
        {
            std::cerr << "[Load] Corrupt save -- resetting.\n";
            m_shelves.clear();
            f.close(); std::remove("books.dat");
        }
    }

    // ── Members ───────────────────────────────────────────────────────────────
    sf::RenderWindow& m_win;
    const sf::Texture& m_shelfTex;
    const sf::Texture& m_bookTex;
    std::vector<Shelf> m_shelves;
    float              m_width, m_spacing;
    float              m_scrollOff = 0.f;
    sf::View           m_view;
};

// =============================================================================
// Screen state
// =============================================================================
enum class Screen { MainMenu, Options, ReadingRoom, Transition };

// =============================================================================
// Window helpers (fullscreen toggle)
// =============================================================================
static bool s_isFullscreen = true;

static void toggleFullscreen(sf::RenderWindow& window,
    const sf::Font& font,
    AmbientAudioPlayer& audio)
{
    bool wasPlaying = audio.isPlaying();
    audio.pause();

    s_isFullscreen = !s_isFullscreen;
    sf::VideoMode desktop = sf::VideoMode::getDesktopMode();

    if (s_isFullscreen)
        window.create(desktop, "Reading Room", sf::Style::Fullscreen);
    else
        window.create(sf::VideoMode(1280, 720), "Reading Room",
            sf::Style::Titlebar | sf::Style::Close | sf::Style::Resize);

    window.setFramerateLimit(60);
    enableDropOnWindow(window);
    ImGui::SFML::Init(window, false);

    if (wasPlaying) audio.play();
}

// =============================================================================
// main
// =============================================================================
int main()
{
    initAssetPaths();

    // Redirect cerr to a log file — no console window in release build
    static std::ofstream g_logFile("ReadingRoom.log");
    if (g_logFile.is_open()) std::cerr.rdbuf(g_logFile.rdbuf());

    FPDF_InitLibrary();

    sf::VideoMode    desktop = sf::VideoMode::getDesktopMode();
    sf::RenderWindow window(desktop, "Reading Room", sf::Style::Fullscreen);
    window.setFramerateLimit(60);
    enableDropOnWindow(window);

    ImGui::SFML::Init(window, false);

    auto W = [&] { return static_cast<float>(window.getSize().x); };
    auto H = [&] { return static_cast<float>(window.getSize().y); };

    const float POPUP_W = desktop.width * 0.70f;
    const float POPUP_H = desktop.height * 0.90f;
    const float FONT_SZ = POPUP_H * 0.034f;
    const float BODY_SZ = FONT_SZ * 0.85f;
    const float FIELD_H = POPUP_H * 0.07f;
    const float PANEL_W = 600.f;
    const float PANEL_GAP = 40.f;

    // ── Fonts ─────────────────────────────────────────────────────────────────
    ImGuiIO& io = ImGui::GetIO();
    ImFont* popupFont = io.Fonts->AddFontFromFileTTF(ASSET_FONT_ENCHANTED.c_str(), FONT_SZ);
    if (!popupFont) std::cerr << "[ImGui] popupFont failed\n";
    ImFont* infoFont = io.Fonts->AddFontFromFileTTF(ASSET_FONT_ENCHANTED.c_str(), BODY_SZ);
    if (!infoFont)  std::cerr << "[ImGui] infoFont failed\n";
    ImGui::SFML::UpdateFontTexture();

    // ── SFML resources ────────────────────────────────────────────────────────
    sf::Clock   deltaClock;
    sf::Texture btnTex, shelfTex, bookTex;
    sf::Font    font;

    if (!btnTex.loadFromFile(ASSET_BTN))      std::cerr << "[SFML] btnTex failed\n";
    if (!shelfTex.loadFromFile(ASSET_SHELF))  std::cerr << "[SFML] shelfTex failed\n";
    if (!bookTex.loadFromFile(ASSET_BOOK))    std::cerr << "[SFML] bookTex failed\n";
    if (!font.loadFromFile(ASSET_FONT_FAITH)) std::cerr << "[SFML] font failed\n";

    // ── Shared ImGui colours ──────────────────────────────────────────────────
    const ImVec4 C_WinBg = { 0.13f, 0.10f, 0.08f, 1.f };
    const ImVec4 C_TitleBg = { 0.25f, 0.15f, 0.08f, 1.f };
    const ImVec4 C_TitleAc = { 0.40f, 0.22f, 0.08f, 1.f };
    const ImVec4 C_Text = { 0.95f, 0.88f, 0.75f, 1.f };
    const ImVec4 C_FrBg = { 0.20f, 0.16f, 0.12f, 1.f };
    const ImVec4 C_FrHov = { 0.30f, 0.22f, 0.14f, 1.f };
    const ImVec4 C_FrAct = { 0.35f, 0.26f, 0.16f, 1.f };
    const ImVec4 C_Btn = { 0.30f, 0.20f, 0.10f, 1.f };
    const ImVec4 C_BtnHov = { 0.45f, 0.30f, 0.15f, 1.f };
    const ImVec4 C_BtnAct = { 0.20f, 0.12f, 0.06f, 1.f };

    // ── Screen / transition state ─────────────────────────────────────────────
    Screen cur = Screen::MainMenu;
    Screen next = Screen::MainMenu;
    float  transT = 0.f;
    const float TRANS_DUR = 0.5f;

    const sf::Vector2f SZ = { 100.f,  50.f };
    const sf::Vector2f BIG = { 500.f, 140.f };
    const float GAP = 20.f;

    // ── Systems ───────────────────────────────────────────────────────────────
    ShelfManager       shelf(window, shelfTex, bookTex, 550.f, 0.f);
    PdfViewer          pdfViewer;
    AmbientAudioPlayer audioPlayer;

    auto goTo = [&](Screen s) { next = s; transT = 0.f; cur = Screen::Transition; };

    // ── Main-menu buttons ─────────────────────────────────────────────────────
    Button bRoom(btnTex, font, "Reading Room",
        { desktop.width / 2.f,  desktop.height / 1.4f }, [&] { goTo(Screen::ReadingRoom); }, BIG);
    Button bOpt(btnTex, font, "Options",
        { desktop.width / 1.2f, desktop.height / 1.4f }, [&] { goTo(Screen::Options);     }, BIG);
    Button bExit(btnTex, font, "Exit",
        { desktop.width / 5.8f, desktop.height / 1.4f }, [&] { window.close(); }, BIG);
    Button bBack(btnTex, font, "Back",
        { SZ.x / 2.f + 10.f, SZ.y / 2.f + 10.f }, [&] { goTo(Screen::MainMenu);    }, SZ);
    Button bAddSh(btnTex, font, "+", {}, [&] { shelf.addShelf();             }, SZ);
    Button bRemSh(btnTex, font, "-", {}, [&] { shelf.removeLastEmptyShelf(); }, SZ);

    // ── Add/Edit Book popup state ─────────────────────────────────────────────
    bool   showPopup = false;
    bool   editMode = false;
    size_t editSi = 0;
    size_t editSlot = 0;

    char  bTitle[128] = {};
    char  bAuthors[128] = {};
    char  bGenre[128] = {};
    int   bObjIdx = 0;
    float bColor[4] = { 1.f, 1.f, 1.f, 1.f };
    char  bYear[8] = {};
    char  bPub[128] = {};
    int   bPages = 0;
    char  bSyn[2048] = {};
    char  bCover[512] = {};
    char  bPdf[512] = {};
    int   dropTarget = 0;   // 1=cover, 2=pdf, 3=audio

    const char* objectives[] = { "Education", "Entertainment", "Reference", "Research" };

    auto resetPopup = [&] {
        showPopup = false; editMode = false; dropTarget = 0;
        bTitle[0] = bAuthors[0] = bGenre[0] = bYear[0] =
            bPub[0] = bSyn[0] = bCover[0] = bPdf[0] = '\0';
        bObjIdx = 0; bPages = 0;
        bColor[0] = bColor[1] = bColor[2] = bColor[3] = 1.f;
        };

    // ── Search / sort ─────────────────────────────────────────────────────────
    char        searchQ[256] = {};
    int         sortField = 0;
    bool        sortAsc = true;
    const char* sortFields[] = { "None","Title","Author","Year",
                                 "Genre","Publisher","Objective","Tint" };

    // ── Reading-room action buttons ───────────────────────────────────────────
    Button bAddBook(btnTex, font, "Add Book",
        {}, [&] { resetPopup(); showPopup = true; }, SZ);
    Button bRemBook(btnTex, font, "Remove Book",
        {}, [&] { shelf.removeLastBook(); }, SZ);
    {
        float tx = W() - SZ.x / 2.f - 10.f, ty = SZ.y / 2.f + 10.f;
        bAddBook.setPosition({ tx,                ty });
        bRemBook.setPosition({ tx - (SZ.x + GAP), ty });
    }

    // ── Audio input buffer (Options screen) ───────────────────────────────────
    char  audioPathBuf[512] = {};
    float volumeSlider = audioPlayer.getVolume();

    // ── Hover panel state ─────────────────────────────────────────────────────
    const Book* lastHov = nullptr;
    float       panelScY = 0.f;
    const float SC_STEP = 30.f;
    const float PANEL_MH = desktop.height * 0.85f;

    sf::Clock imguiClock;

    // =========================================================================
    // Main loop
    // =========================================================================
    while (window.isOpen())
    {
        float dt = deltaClock.restart().asSeconds();

        audioPlayer.update();

        // ── Events ────────────────────────────────────────────────────────────
        sf::Event ev;
        while (window.pollEvent(ev))
        {
            ImGui::SFML::ProcessEvent(ev);
            if (ev.type == sf::Event::Closed) window.close();

            if (ev.type == sf::Event::KeyPressed &&
                ev.key.code == sf::Keyboard::Escape)
            {
                if (pdfViewer.isOpen())  pdfViewer.close();
                else if (showPopup) { showPopup = false; editMode = false; dropTarget = 0; }
                else                          window.close();
            }

            if (ev.type == sf::Event::MouseWheelScrolled &&
                cur == Screen::ReadingRoom &&
                !pdfViewer.isOpen() &&
                !ImGui::GetIO().WantCaptureMouse)
                shelf.handleScroll(ev.mouseWheelScroll.delta, SZ.y + 10.f);
        }

        // ── PDF close report ──────────────────────────────────────────────────
        if (g_hasPdfReport)
        {
            g_hasPdfReport = false;
            auto& rpt = g_pdfReport;
            if (rpt.id.si < shelf.getShelves().size())
            {
                auto& slots = shelf.getShelves()[rpt.id.si].getSlots();
                if (rpt.id.slot < slots.size() && !slots[rpt.id.slot].isEmpty())
                {
                    Book* b = slots[rpt.id.slot].book.get();
                    b->setLastPage(rpt.lastPage);
                    b->setLastOpened(rpt.openedAt);
                    b->addReadTime(rpt.duration);
                    shelf.save();
                }
            }
        }

        // ── Right-click → Edit popup ──────────────────────────────────────────
        if (g_hasRightClick && !showPopup && !pdfViewer.isOpen())
        {
            g_hasRightClick = false;
            auto& id = g_rightClickId;
            if (id.si < shelf.getShelves().size())
            {
                auto& slots = shelf.getShelves()[id.si].getSlots();
                if (id.slot < slots.size() && !slots[id.slot].isEmpty())
                {
                    const Book* b = slots[id.slot].book.get();
                    safeCopy(bTitle, b->getTitle());
                    safeCopy(bAuthors, b->getAuthors());
                    safeCopy(bGenre, b->getGenre());
                    bObjIdx = 0;
                    for (int k = 0; k < IM_ARRAYSIZE(objectives); ++k)
                        if (b->getObjective() == objectives[k]) { bObjIdx = k; break; }
                    safeCopy(bYear, b->getYear());
                    safeCopy(bPub, b->getPublisher());
                    bPages = b->getPages();
                    safeCopy(bSyn, b->getSynopsis());
                    safeCopy(bCover, b->getCoverPath());
                    safeCopy(bPdf, b->getPdfPath());
                    sf::Color bc = b->getColor();
                    bColor[0] = bc.r / 255.f;
                    bColor[1] = bc.g / 255.f;
                    bColor[2] = bc.b / 255.f;
                    bColor[3] = bc.a / 255.f;
                    editMode = true;
                    editSi = id.si;
                    editSlot = id.slot;
                    showPopup = true;
                }
            }
        }
        else { g_hasRightClick = false; }

        // ── File drops ────────────────────────────────────────────────────────
        if (!g_droppedFiles.empty() && showPopup)
        {
            const std::string& dr = g_droppedFiles.back();
            if (dropTarget == 1) safeCopy(bCover, dr);
            else if (dropTarget == 2) safeCopy(bPdf, dr);
        }
        if (!g_droppedFiles.empty() && dropTarget == 3 && cur == Screen::Options)
            safeCopy(audioPathBuf, g_droppedFiles.back());
        g_droppedFiles.clear();

        window.clear(sf::Color::Black);

        // ── Screen rendering ──────────────────────────────────────────────────
        if (!pdfViewer.isOpen())
        {
            switch (cur)
            {
            case Screen::MainMenu:
                bRoom.update(window, dt);  bOpt.update(window, dt);  bExit.update(window, dt);
                bRoom.draw(window);        bOpt.draw(window);         bExit.draw(window);
                break;

            case Screen::Options:
                bBack.update(window, dt);
                bBack.draw(window);
                break;

            case Screen::ReadingRoom:
            {
                shelf.applySearch(searchQ);
                shelf.update();

                if (g_hasBookClick)
                {
                    g_hasBookClick = false;
                    auto& id = g_bookClick;
                    if (id.si < shelf.getShelves().size())
                    {
                        auto& slots = shelf.getShelves()[id.si].getSlots();
                        if (id.slot < slots.size() && !slots[id.slot].isEmpty())
                        {
                            const Book* b = slots[id.slot].book.get();
                            if (!b->getPdfPath().empty())
                                pdfViewer.open(b->getPdfPath(), id, b->getLastPage());
                        }
                    }
                }
                else { g_hasBookClick = false; }

                shelf.draw();

                float wy = shelf.getLastShelfBottom() + 10.f + SZ.y / 2.f;
                float sy = shelf.worldToScreenY(wy);
                float cx = shelf.getCenterX();
                float sx = cx - (SZ.x + GAP) / 2.f - 10.f;

                bRemSh.setPosition({ sx,              sy });
                bAddSh.setPosition({ sx + SZ.x + GAP, sy });
                bRemSh.update(window, dt);   bAddSh.update(window, dt);
                bAddBook.update(window, dt); bRemBook.update(window, dt);
                bBack.update(window, dt);
                bRemSh.draw(window);   bAddSh.draw(window);
                bAddBook.draw(window); bRemBook.draw(window);
                bBack.draw(window);
                break;
            }

            case Screen::Transition:
            {
                sf::Text t("Loading...", font, 50);
                t.setOrigin(t.getLocalBounds().width / 2.f, t.getLocalBounds().height / 2.f);
                t.setPosition(desktop.width / 2.f, desktop.height / 2.f);
                window.draw(t);
                transT += dt;
                if (transT >= TRANS_DUR) cur = next;
                break;
            }
            }
        }
        else
        {
            if (cur == Screen::ReadingRoom)
            {
                shelf.applySearch(searchQ);
                shelf.draw();
            }
        }

        pdfViewer.drawSFML(window);

        // =====================================================================
        // ImGui
        // =====================================================================
        ImGui::SFML::Update(window, imguiClock.restart());

        auto pushWarmStyle = [&] {
            ImGui::PushStyleColor(ImGuiCol_WindowBg, C_WinBg);
            ImGui::PushStyleColor(ImGuiCol_TitleBg, C_TitleBg);
            ImGui::PushStyleColor(ImGuiCol_TitleBgActive, C_TitleAc);
            ImGui::PushStyleColor(ImGuiCol_Text, C_Text);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, C_FrBg);
            ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, C_FrHov);
            ImGui::PushStyleColor(ImGuiCol_FrameBgActive, C_FrAct);
            ImGui::PushStyleColor(ImGuiCol_Button, C_Btn);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, C_BtnHov);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, C_BtnAct);
            ImGui::PushStyleColor(ImGuiCol_PopupBg, C_WinBg);
            ImGui::PushStyleColor(ImGuiCol_Header, C_Btn);
            ImGui::PushStyleColor(ImGuiCol_HeaderHovered, C_BtnHov);
            ImGui::PushStyleColor(ImGuiCol_HeaderActive, C_BtnAct);
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 10.f, 8.f });
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, { 8.f,  6.f });
            ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.f);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 4.f);
            };
        auto popWarmStyle = [] {
            ImGui::PopStyleVar(4);
            ImGui::PopStyleColor(14);
            };

        if (pdfViewer.isOpen())
        {
            pdfViewer.drawImGui(W(), H(),
                C_WinBg, C_Text, C_Btn, C_BtnHov, C_BtnAct, C_FrBg, infoFont);
        }
        else
        {
            // ── Options screen ────────────────────────────────────────────────
            if (cur == Screen::Options)
            {
                const float OPT_W = std::min(820.f, W() * 0.65f);
                const float OPT_H = H() * 0.80f;

                pushWarmStyle();
                ImGui::PushFont(infoFont);

                ImGui::SetNextWindowPos({ W() * 0.5f, H() * 0.5f },
                    ImGuiCond_Always, { 0.5f, 0.5f });
                ImGui::SetNextWindowSize({ OPT_W, OPT_H }, ImGuiCond_Always);
                ImGui::Begin("Options", nullptr,
                    ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                    ImGuiWindowFlags_NoSavedSettings);

                // ── Section: Window ───────────────────────────────────────────
                ImGui::PushStyleColor(ImGuiCol_Text, { 0.95f, 0.80f, 0.45f, 1.f });
                ImGui::TextUnformatted("Window");
                ImGui::PopStyleColor();
                ImGui::Separator(); ImGui::Spacing();

                const char* fsLabel = s_isFullscreen
                    ? "Switch to Windowed Mode"
                    : "Switch to Fullscreen Mode";
                if (ImGui::Button(fsLabel, { OPT_W * 0.45f, 36.f }))
                    toggleFullscreen(window, font, audioPlayer);

                ImGui::Spacing();
                ImGui::TextDisabled(s_isFullscreen
                    ? "Currently: Fullscreen"
                    : "Currently: Windowed (1280 x 720)");

                ImGui::Spacing(); ImGui::Spacing();

                // ── Section: Ambient Music ────────────────────────────────────
                ImGui::PushStyleColor(ImGuiCol_Text, { 0.95f, 0.80f, 0.45f, 1.f });
                ImGui::TextUnformatted("Ambient Music");
                ImGui::PopStyleColor();
                ImGui::Separator(); ImGui::Spacing();

                if (audioPlayer.isPlaying())
                {
                    if (ImGui::Button("|| Pause", { 90.f, 0.f })) audioPlayer.pause();
                }
                else
                {
                    if (ImGui::Button("|> Play", { 90.f, 0.f })) audioPlayer.play();
                }
                ImGui::SameLine(0.f, 8.f);
                if (ImGui::Button("|<< Prev", { 90.f, 0.f })) audioPlayer.prev();
                ImGui::SameLine(0.f, 8.f);
                if (ImGui::Button("Next >>|", { 90.f, 0.f })) audioPlayer.next();

                ImGui::Spacing();
                ImGui::Text("Volume");
                ImGui::SameLine();
                ImGui::SetNextItemWidth(OPT_W - ImGui::GetCursorPosX() - 20.f);
                if (ImGui::SliderFloat("##vol", &volumeSlider, 0.f, 100.f, "%.0f%%"))
                    audioPlayer.setVolume(volumeSlider);

                const auto& songs = audioPlayer.getSongs();
                if (!songs.empty())
                {
                    size_t ci = audioPlayer.getCurrentIdx();
                    ImGui::Spacing();
                    ImGui::TextDisabled("Now playing (%zu / %zu):", ci + 1, songs.size());
                    ImGui::SameLine();
                    ImGui::PushStyleColor(ImGuiCol_Text, { 0.75f, 0.95f, 0.65f, 1.f });
                    ImGui::TextWrapped("%s",
                        AmbientAudioPlayer::displayName(songs[ci]).c_str());
                    ImGui::PopStyleColor();
                }

                ImGui::Spacing();
                ImGui::Separator();
                ImGui::Spacing();

                ImGui::TextDisabled("Add a song (enter full path or drop file):");
                ImGui::SetNextItemWidth(OPT_W - 140.f - 20.f);
                ImGui::InputTextWithHint("##audiopath",
                    "C:\\Music\\ambient.ogg", audioPathBuf, IM_ARRAYSIZE(audioPathBuf));
                ImGui::SameLine(0.f, 6.f);

                bool dropAudio = (dropTarget == 3);
                if (dropAudio) ImGui::PushStyleColor(ImGuiCol_Button, { 0.55f, 0.35f, 0.10f, 1.f });
                if (ImGui::Button(dropAudio ? "Waiting..." : "Drop here##aud", { 120.f, 0.f }))
                    dropTarget = (dropTarget == 3) ? 0 : 3;
                if (dropAudio) ImGui::PopStyleColor();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Click, then drag an audio file (.ogg / .wav / .flac / .mp3)");

                ImGui::SameLine(0.f, 6.f);
                if (ImGui::Button("+ Add##addaudio", { 70.f, 0.f }))
                {
                    std::string path(audioPathBuf);
                    if (!path.empty())
                    {
                        audioPlayer.addSong(path);
                        audioPathBuf[0] = '\0';
                        dropTarget = 0;
                    }
                }

                ImGui::Spacing();
                if (songs.empty())
                {
                    ImGui::TextDisabled("(no songs in playlist)");
                }
                else
                {
                    ImGui::TextDisabled("Playlist:");
                    const float listH = std::min(
                        static_cast<float>(songs.size()) * 28.f + 16.f,
                        OPT_H * 0.30f);
                    ImGui::BeginChild("##playlist", { OPT_W - 40.f, listH }, true);
                    for (size_t i = 0; i < songs.size(); ++i)
                    {
                        bool isCurrent = (i == audioPlayer.getCurrentIdx());
                        if (isCurrent)
                            ImGui::PushStyleColor(ImGuiCol_Text, { 0.75f, 0.95f, 0.65f, 1.f });

                        ImGui::Text("%zu. %s", i + 1,
                            AmbientAudioPlayer::displayName(songs[i]).c_str());

                        if (isCurrent) ImGui::PopStyleColor();

                        ImGui::SameLine(OPT_W - 80.f);
                        char rmId[32];
                        snprintf(rmId, sizeof(rmId), "Remove##rm%zu", i);
                        if (ImGui::SmallButton(rmId))
                            audioPlayer.removeSong(i);
                    }
                    ImGui::EndChild();
                }

                ImGui::End();
                ImGui::PopFont();
                popWarmStyle();
            }

            // ── Hover panels (Reading Room) ───────────────────────────────────
            if (cur == Screen::ReadingRoom)
            {
                sf::Vector2f sm = window.mapPixelToCoords(sf::Mouse::getPosition(window));
                const Book* hov = shelf.getHoveredBook(sm);

                if (hov)
                {
                    if (hov != lastHov) { panelScY = 0.f; lastHov = hov; }

                    if (sf::Keyboard::isKeyPressed(sf::Keyboard::Down))
                        panelScY += SC_STEP * dt * 60.f;
                    if (sf::Keyboard::isKeyPressed(sf::Keyboard::Up))
                        panelScY -= SC_STEP * dt * 60.f;
                    if (panelScY < 0.f) panelScY = 0.f;

                    auto pushPS = [] {
                        ImGui::PushStyleColor(ImGuiCol_WindowBg, { 0.13f, 0.10f, 0.08f, 0.95f });
                        ImGui::PushStyleColor(ImGuiCol_Text, { 0.95f, 0.88f, 0.75f, 1.f });
                        ImGui::PushStyleColor(ImGuiCol_Border, { 0.40f, 0.22f, 0.08f, 1.f });
                        ImGui::PushStyleColor(ImGuiCol_Separator, { 0.40f, 0.22f, 0.08f, 1.f });
                        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, { 0,0,0,0 });
                        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, { 0,0,0,0 });
                        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, { 0,0,0,0 });
                        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabActive, { 0,0,0,0 });
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, { 24.f, 24.f });
                        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, { 10.f, 20.f });
                        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 6.f);
                        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarSize, 1.f);
                        };
                    auto popPS = [] {
                        ImGui::PopStyleVar(4);
                        ImGui::PopStyleColor(8);
                        };

                    float cx2 = shelf.getCenterX();
                    float halfSh = shelf.getShelfWidth() * 0.5f;
                    float panelY = H() * 0.5f;

                    // Cover panel
                    const sf::Texture* covTex = hov->getCoverTexture();
                    if (covTex)
                    {
                        pushPS(); ImGui::PushFont(infoFont);
                        float px = cx2 - halfSh - PANEL_GAP - PANEL_W;
                        ImGui::SetNextWindowPos({ px, panelY }, ImGuiCond_Always, { 0.f, 0.5f });
                        ImGui::SetNextWindowSize({ PANEL_W, PANEL_MH }, ImGuiCond_Always);
                        ImGui::Begin("##cov", nullptr,
                            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);

                        float padX = ImGui::GetStyle().WindowPadding.x;
                        float padY = ImGui::GetStyle().WindowPadding.y;
                        float availW = PANEL_W - padX * 2.f;
                        float availH = PANEL_MH - padY * 2.f;
                        float imgW = static_cast<float>(covTex->getSize().x);
                        float imgH = static_cast<float>(covTex->getSize().y);
                        float sc = std::min(availW / imgW, availH / imgH);
                        float dw = imgW * sc;
                        float dh = imgH * sc;
                        ImGui::SetCursorPosX((PANEL_W - dw) * 0.5f);
                        ImGui::SetCursorPosY((PANEL_MH - dh) * 0.5f);
                        ImGui::Image(*covTex, sf::Vector2f(dw, dh));

                        ImGui::End();
                        ImGui::PopFont(); popPS();
                    }

                    // Info panel
                    {
                        pushPS(); ImGui::PushFont(infoFont);
                        float px = cx2 + halfSh + PANEL_GAP;
                        ImGui::SetNextWindowPos({ px, panelY }, ImGuiCond_Always, { 0.f, 0.5f });
                        ImGui::SetNextWindowSizeConstraints({ PANEL_W, 0.f }, { PANEL_W, PANEL_MH });
                        ImGui::SetNextWindowSize({ PANEL_W, PANEL_MH }, ImGuiCond_Always);
                        ImGui::SetNextWindowScroll({ 0.f, panelScY });
                        ImGui::Begin("##info", nullptr,
                            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                            ImGuiWindowFlags_NoScrollWithMouse);

                        float mxSc = ImGui::GetScrollMaxY();
                        if (panelScY > mxSc) panelScY = mxSc;

                        sf::Color bc = hov->getColor();
                        ImGui::ColorButton("##spine",
                            { bc.r / 255.f, bc.g / 255.f, bc.b / 255.f, bc.a / 255.f },
                            ImGuiColorEditFlags_NoTooltip, { PANEL_W - 48.f, 18.f });

                        ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();

                        auto row = [&](const char* lbl, const std::string& v) {
                            if (v.empty()) return;
                            ImGui::TextDisabled("%s", lbl);
                            ImGui::TextWrapped("%s", v.c_str());
                            ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();
                            };

                        row("TITLE", hov->getTitle());
                        row("AUTHORS", hov->getAuthors());
                        row("GENRE", hov->getGenre());
                        row("OBJECTIVE", hov->getObjective());
                        row("YEAR", hov->getYear());
                        row("PUBLISHER", hov->getPublisher());
                        if (hov->getPages() > 0)
                        {
                            ImGui::TextDisabled("PAGES");
                            ImGui::Text("%d", hov->getPages());
                            ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();
                        }
                        row("SYNOPSIS", hov->getSynopsis());

                        // Reading stats
                        bool hasStats = !hov->getLastOpened().empty() ||
                            hov->getTotalReadTime() > 0.f ||
                            hov->getLastPage() > 0;
                        if (hasStats)
                        {
                            ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();
                            ImGui::PushStyleColor(ImGuiCol_Text, { 0.75f, 0.60f, 0.30f, 1.f });
                            ImGui::TextUnformatted("READING STATS");
                            ImGui::PopStyleColor();
                            ImGui::Spacing();

                            if (!hov->getLastOpened().empty())
                            {
                                ImGui::TextDisabled("Last Opened");
                                ImGui::Text("%s", hov->getLastOpened().c_str());
                                ImGui::Spacing();
                            }
                            if (hov->getTotalReadTime() > 0.f)
                            {
                                ImGui::TextDisabled("Time Read");
                                ImGui::Text("%s",
                                    formatDuration(hov->getTotalReadTime()).c_str());
                                ImGui::Spacing();
                            }
                            if (hov->getLastPage() > 0)
                            {
                                ImGui::TextDisabled("Last Page Read");
                                if (hov->getPages() > 0)
                                    ImGui::Text("Page %d / %d",
                                        hov->getLastPage() + 1, hov->getPages());
                                else
                                    ImGui::Text("Page %d", hov->getLastPage() + 1);
                                ImGui::Spacing();
                            }
                            ImGui::Separator(); ImGui::Spacing();
                        }

                        if (!hov->getPdfPath().empty())
                        {
                            ImGui::Spacing();
                            ImGui::TextDisabled("Left-click to open PDF");
                        }
                        ImGui::TextDisabled("Right-click to edit");

                        if (!hov->getCoverPath().empty() && !covTex)
                        {
                            ImGui::Spacing();
                            ImGui::TextDisabled("(cover image not found)");
                        }

                        ImGui::End();
                        ImGui::PopFont(); popPS();
                    }
                }
                else { lastHov = nullptr; panelScY = 0.f; }
            }

            // ── Search / Sort bar (Reading Room) ──────────────────────────────
            if (cur == Screen::ReadingRoom)
            {
                pushWarmStyle();
                ImGui::PushFont(infoFont);

                const float BAR_W = std::max(300.f, std::min(820.f, W() - 260.f));
                ImGui::SetNextWindowPos({ W() * 0.5f, 8.f }, ImGuiCond_Always, { 0.5f, 0.f });
                ImGui::SetNextWindowSize({ BAR_W, 0.f }, ImGuiCond_Always);
                ImGui::Begin("##bar", nullptr,
                    ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                    ImGuiWindowFlags_AlwaysAutoResize);

                float sw = std::max(10.f, BAR_W - 160.f - 80.f - 36.f);
                ImGui::SetNextItemWidth(sw);
                ImGui::InputTextWithHint("##srch",
                    "Search by title, author, genre, year...",
                    searchQ, IM_ARRAYSIZE(searchQ));

                ImGui::SameLine();
                std::string cLbl = std::string("Sort: ") + sortFields[sortField];
                ImGui::SetNextItemWidth(160.f);
                if (ImGui::BeginCombo("##srt", cLbl.c_str()))
                {
                    for (int i = 0; i < IM_ARRAYSIZE(sortFields); ++i)
                    {
                        bool sel = (sortField == i);
                        if (ImGui::Selectable(sortFields[i], sel))
                        {
                            sortField = i;
                            shelf.sortBooks(sortField, sortAsc);
                        }
                        if (sel) ImGui::SetItemDefaultFocus();
                    }
                    ImGui::EndCombo();
                }

                ImGui::SameLine();
                if (ImGui::Button(sortAsc ? "ASC  v" : "DESC ^", { 80.f, 0.f }))
                {
                    sortAsc = !sortAsc;
                    shelf.sortBooks(sortField, sortAsc);
                }
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("%s", sortAsc
                        ? "Ascending — click for descending"
                        : "Descending — click for ascending");

                ImGui::End();
                ImGui::PopFont();
                popWarmStyle();
            }

            // ── Add / Edit Book popup ─────────────────────────────────────────
            if (showPopup)
            {
                ImGui::PushStyleColor(ImGuiCol_WindowBg, C_WinBg);
                ImGui::PushStyleColor(ImGuiCol_TitleBg, C_TitleBg);
                ImGui::PushStyleColor(ImGuiCol_TitleBgActive, C_TitleAc);
                ImGui::PushStyleColor(ImGuiCol_Text, C_Text);
                ImGui::PushStyleColor(ImGuiCol_FrameBg, C_FrBg);
                ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, C_FrHov);
                ImGui::PushStyleColor(ImGuiCol_FrameBgActive, C_FrAct);
                ImGui::PushStyleColor(ImGuiCol_Button, C_Btn);
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, C_BtnHov);
                ImGui::PushStyleColor(ImGuiCol_ButtonActive, C_BtnAct);
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                    { POPUP_W * 0.01f, FIELD_H * 0.25f });
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,
                    { POPUP_W * 0.01f, POPUP_H * 0.012f });
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
                    { POPUP_W * 0.04f, POPUP_H * 0.025f });
                ImGui::PushFont(popupFont);

                ImGui::SetNextWindowPos({ W() * 0.5f, H() * 0.5f },
                    ImGuiCond_Always, { 0.5f, 0.5f });
                ImGui::SetNextWindowSize({ POPUP_W, POPUP_H }, ImGuiCond_Always);

                const char* popupTitle = editMode ? "Edit Book" : "Add Book";
                ImGui::Begin(popupTitle, &showPopup, ImGuiWindowFlags_NoResize);
                if (!showPopup) { editMode = false; dropTarget = 0; }

                const float lblW = ImGui::CalcTextSize("Cover image").x + 20.f;
                const float fldW = POPUP_W - POPUP_W * 0.08f - lblW;

                ImGui::SetNextItemWidth(fldW); ImGui::InputText("Title", bTitle, IM_ARRAYSIZE(bTitle));
                ImGui::SetNextItemWidth(fldW); ImGui::InputText("Authors", bAuthors, IM_ARRAYSIZE(bAuthors));
                ImGui::SetNextItemWidth(fldW); ImGui::InputText("Genre", bGenre, IM_ARRAYSIZE(bGenre));
                ImGui::SetNextItemWidth(fldW);
                ImGui::Combo("Objective", &bObjIdx, objectives, IM_ARRAYSIZE(objectives));
                ImGui::SetNextItemWidth(fldW);
                ImGui::InputText("Year", bYear, IM_ARRAYSIZE(bYear),
                    ImGuiInputTextFlags_CharsDecimal);
                ImGui::SetNextItemWidth(fldW); ImGui::InputText("Publisher", bPub, IM_ARRAYSIZE(bPub));
                ImGui::SetNextItemWidth(fldW); ImGui::InputInt("Pages", &bPages);
                if (bPages < 0) bPages = 0;
                ImGui::SetNextItemWidth(fldW);
                ImGui::InputTextMultiline("Synopsis", bSyn, IM_ARRAYSIZE(bSyn),
                    { fldW, POPUP_H * 0.10f });

                ImGui::Spacing();
                ImGui::PushItemWidth(fldW);
                ImGui::ColorPicker4("##col", bColor,
                    ImGuiColorEditFlags_AlphaBar |
                    ImGuiColorEditFlags_PickerHueWheel |
                    ImGuiColorEditFlags_NoSidePreview |
                    ImGuiColorEditFlags_NoSmallPreview);
                ImGui::PopItemWidth();

                ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();

                ImGui::SetNextItemWidth(fldW);
                ImGui::InputText("Cover image", bCover, IM_ARRAYSIZE(bCover));
                ImGui::SameLine();
                bool cvAct = (dropTarget == 1);
                if (cvAct) ImGui::PushStyleColor(ImGuiCol_Button, { 0.55f, 0.35f, 0.10f, 1.f });
                if (ImGui::Button(cvAct ? "Waiting..." : "Drop here##cv", { 110.f, 0.f }))
                    dropTarget = (dropTarget == 1) ? 0 : 1;
                if (cvAct) ImGui::PopStyleColor();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Click, then drag an image file onto the window");

                ImGui::SetNextItemWidth(fldW);
                ImGui::InputText("PDF file", bPdf, IM_ARRAYSIZE(bPdf));
                ImGui::SameLine();
                bool pdfAct = (dropTarget == 2);
                if (pdfAct) ImGui::PushStyleColor(ImGuiCol_Button, { 0.55f, 0.35f, 0.10f, 1.f });
                if (ImGui::Button(pdfAct ? "Waiting..." : "Drop here##pdf", { 110.f, 0.f }))
                    dropTarget = (dropTarget == 2) ? 0 : 2;
                if (pdfAct) ImGui::PopStyleColor();
                if (ImGui::IsItemHovered())
                    ImGui::SetTooltip("Click, then drag a PDF file onto the window");

                // Show existing stats in edit mode (read-only)
                if (editMode)
                {
                    auto& slots = shelf.getShelves()[editSi].getSlots();
                    if (editSlot < slots.size() && !slots[editSlot].isEmpty())
                    {
                        const Book* eb = slots[editSlot].book.get();
                        if (!eb->getLastOpened().empty() ||
                            eb->getTotalReadTime() > 0.f ||
                            eb->getLastPage() > 0)
                        {
                            ImGui::Spacing(); ImGui::Separator(); ImGui::Spacing();
                            ImGui::PushStyleColor(ImGuiCol_Text, { 0.75f, 0.60f, 0.30f, 1.f });
                            ImGui::TextUnformatted("Reading stats (preserved on save)");
                            ImGui::PopStyleColor();
                            ImGui::Spacing();
                            if (!eb->getLastOpened().empty())
                                ImGui::Text("Last opened: %s", eb->getLastOpened().c_str());
                            if (eb->getTotalReadTime() > 0.f)
                                ImGui::Text("Time read: %s",
                                    formatDuration(eb->getTotalReadTime()).c_str());
                            if (eb->getLastPage() > 0)
                                ImGui::Text("Bookmark: page %d", eb->getLastPage() + 1);
                        }
                    }
                }

                ImGui::Spacing();

                const float BW = POPUP_W * 0.20f;
                const float BH = POPUP_H * 0.06f;

                if (ImGui::Button("Confirm", { BW, BH }))
                {
                    sf::Color col(
                        static_cast<sf::Uint8>(bColor[0] * 255),
                        static_cast<sf::Uint8>(bColor[1] * 255),
                        static_cast<sf::Uint8>(bColor[2] * 255),
                        static_cast<sf::Uint8>(bColor[3] * 255));
                    std::string cp(bCover), pp(bPdf);

                    if (editMode)
                    {
                        auto& slots = shelf.getShelves()[editSi].getSlots();
                        int         savedLP = 0;
                        std::string savedLO;
                        float       savedTRT = 0.f;
                        if (editSlot < slots.size() && !slots[editSlot].isEmpty())
                        {
                            savedLP = slots[editSlot].book->getLastPage();
                            savedLO = slots[editSlot].book->getLastOpened();
                            savedTRT = slots[editSlot].book->getTotalReadTime();
                        }
                        auto nb = std::make_unique<Book>(
                            &shelf.getBookTexture(),
                            sf::Vector2f{ BOOK_SLOT_W, BOOK_SLOT_H },
                            col,
                            bTitle, bAuthors, bGenre, objectives[bObjIdx],
                            bYear, bPub, bPages, bSyn, cp, pp,
                            savedLP, savedLO, savedTRT);
                        shelf.replaceBook(editSi, editSlot, std::move(nb));
                    }
                    else
                    {
                        if (!shelf.getShelves().empty())
                        {
                            Book nb(&shelf.getBookTexture(),
                                { BOOK_SLOT_W, BOOK_SLOT_H },
                                col,
                                bTitle, bAuthors, bGenre, objectives[bObjIdx],
                                bYear, bPub, bPages, bSyn, cp, pp);
                            shelf.getShelves().back().addBook(nb, shelf.getBookTexture());
                            shelf.save();
                        }
                    }
                    resetPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button("Cancel", { BW, BH })) resetPopup();

                ImGui::End();
                ImGui::PopFont();
                ImGui::PopStyleVar(3);
                ImGui::PopStyleColor(10);
            }
        } // end !pdfViewer.isOpen()

        ImGui::SFML::Render(window);
        window.display();

    } // end main loop

    // =========================================================================
    // Safe shutdown — FIX for access-violation on exit
    //
    // Destruction order matters for OpenGL-backed SFML objects:
    //   1. Close any open PDF session (flushes report, releases FPDF_DOCUMENT)
    //   2. Destroy every Book's sf::Sprite while the GL context is still alive
    //   3. Release all sf::Texture objects in the cache while GL is still alive
    //   4. Shut down ImGui (releases its GL resources)
    //   5. Destroy the PDFium library
    //   6. The window (and its GL context) is destroyed last by the stack
    // =========================================================================
    if (pdfViewer.isOpen())
        pdfViewer.close();          // flush PDF session report cleanly

    shelf.destroyAllBooks();        // drop every sf::Sprite before GL teardown
    clearTextureCache();            // drop every sf::Texture before GL teardown

    ImGui::SFML::Shutdown();
    FPDF_DestroyLibrary();

    return 0;
    // window destructor runs here — GL context dies last, safely
}