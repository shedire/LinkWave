#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_audio_processors/juce_audio_processors.h>
#include "Analysis.h"
#include "Fonts.h"

using juce::String;

static String utf (const char* s) { return String::fromUTF8 (s); }

static const char* const noteNames[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

static String keyName (int root, bool minor)
{
    return String (noteNames[((root % 12) + 12) % 12]) + (minor ? " minor" : " major");
}

static String bpmText (double bpm)
{
    if (bpm <= 0) return utf ("\xe2\x80\x94");
    auto s = String (bpm, 3);
    while (s.endsWithChar ('0')) s = s.dropLastCharacters (1);
    return s.endsWithChar ('.') ? s.dropLastCharacters (1) : s;
}

static juce::File dataDir()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("BeatGrab");
}

static juce::File tool (const char* name) { return dataDir().getChildFile ("bin").getChildFile (name); }

static String setting (const char* name)
{
    if (auto x = juce::parseXML (dataDir().getChildFile ("settings.xml")))
        return x->getStringAttribute (name);
    return {};
}

static void setSetting (const char* name, const String& value)
{
    dataDir().createDirectory();
    const auto file = dataDir().getChildFile ("settings.xml");
    auto x = juce::parseXML (file);
    if (x == nullptr) x = std::make_unique<juce::XmlElement> ("settings");
    x->setAttribute (name, value);
    x->writeTo (file);
}

static juce::File saveFolder()
{
    const auto path = setting ("folder");
    if (juce::File::isAbsolutePath (path)) return juce::File (path);
    return juce::File::getSpecialLocation (juce::File::userMusicDirectory).getChildFile ("BeatGrab");
}

static void setSaveFolder (const juce::File& folder) { setSetting ("folder", folder.getFullPathName()); }
static bool useMp3() { return setting ("format") == "mp3"; }

static bool isAudio (const juce::File& f) { return f.hasFileExtension ("wav;mp3;flac;aif;aiff;ogg"); }

//==============================================================================
struct Snapshot
{
    String status { "Paste a YouTube link, or drop an audio file here" };
    juce::File file, shifted;
    double bpm = 0.0, tuning = 0.0, progress = 0.0;   // progress < 0: неизвестно сколько ещё
    int root = -1, shift = 0;
    bool minor = false, busy = false, error = false, unsure = false, bpmTagged = false, keyTagged = false;
};

// Всё долгое идёт в фоне, чтобы FL Studio не зависала.
class Worker : public juce::Thread
{
public:
    Worker() : juce::Thread ("BeatGrab worker") {}
    ~Worker() override { stopThread (30000); }

    Snapshot get() const { const juce::ScopedLock l (lock); return state; }
    void set (const Snapshot& s) { const juce::ScopedLock l (lock); state = s; }
    void scaleBpm (double k) { update ([k] (Snapshot& s) { s.bpm *= k; }); }

    void download (const String& link)
    {
        const auto u = link.trim();
        const auto host = juce::URL (u).getDomain().toLowerCase();
        if (! (u.startsWithIgnoreCase ("https://")
               && (host == "youtu.be" || host == "youtube.com" || host.endsWith (".youtube.com"))))
            return fail ("That doesn't look like a YouTube link");
        url = u;
        begin (Job::download, "Connecting to YouTube...");
    }

    void analyseFile (const juce::File& f)
    {
        if (! f.existsAsFile() || ! isAudio (f)) return fail ("Drop a WAV, MP3, FLAC, AIFF or OGG file");
        input = f;
        begin (Job::analyse, "Analysing...");
    }

    void transpose (int semitones)
    {
        const auto s = get();
        if (! s.file.existsAsFile() || semitones == 0) return;
        input = s.file;
        amount = semitones;
        begin (Job::transpose, "Transposing...");
    }

    void updateTools() { begin (Job::update, "Updating tools..."); }

    void run() override
    {
        if (job == Job::download)       runDownload();
        else if (job == Job::analyse)   runAnalysis (input, {});
        else if (job == Job::transpose) runTranspose();
        else                            runUpdate();
    }

private:
    enum class Job { download, analyse, transpose, update };

    void begin (Job j, const String& message)
    {
        if (isThreadRunning()) return;
        job = j;
        update ([&] (Snapshot& s)
        {
            if (j == Job::download || j == Job::analyse) s = {};
            s.busy = true; s.error = false; s.progress = -1.0; s.status = message;
        });
        startThread();
    }

    // Запускает программу, отдаёт каждую строку вывода в onLine, возвращает весь вывод
    template <typename Fn> String execute (const juce::StringArray& args, Fn onLine)
    {
        juce::ChildProcess proc;
        if (! proc.start (args)) return "ERROR: could not start " + args[0];
        juce::MemoryOutputStream log;
        size_t lineStart = 0;
        char buf[64];
        for (;;)
        {
            const int n = proc.readProcessOutput (buf, (int) sizeof (buf));
            if (threadShouldExit()) { proc.kill(); break; }
            if (n <= 0) break;
            log.write (buf, (size_t) n);
            const auto* data = static_cast<const char*> (log.getData());
            for (size_t i = lineStart; i < log.getDataSize(); ++i)
                if (data[i] == '\n' || data[i] == '\r')
                {
                    onLine (String::fromUTF8 (data + lineStart, (int) (i - lineStart)));
                    lineStart = i + 1;
                }
        }
        proc.waitForProcessToFinish (10000);
        return log.toUTF8();
    }

    static String explain (const String& log)
    {
        if (log.contains ("not a bot"))        return "YouTube asked for a bot check. Switch VPN server and retry";
        if (log.contains ("Private video"))    return "This video is private";
        if (log.contains ("confirm your age")) return "This video is age restricted";
        if (log.contains ("Video unavailable")) return "Video unavailable";
        if (log.containsIgnoreCase ("timed out") || log.contains ("Unable to download"))
            return "Can't reach YouTube. Check your connection or VPN";
        return "Download failed. Try Menu > Update tools";
    }

    bool toolsReady()
    {
        return tool ("yt-dlp.exe").existsAsFile() && tool ("deno.exe").existsAsFile()
               && tool ("ffmpeg.exe").existsAsFile();
    }

    void runDownload()
    {
        if (! toolsReady()) return fail ("Tools not found. Run setup_tools.bat first");
        const auto folder = saveFolder();
        if (! folder.createDirectory()) return fail ("Can't write to the selected folder");

        // yt-dlp работает во временной папке, в выбранную попадает только готовый файл
        const bool mp3 = useMp3();
        const String ext = mp3 ? "mp3" : "wav";
        const auto temp = juce::File::getSpecialLocation (juce::File::tempDirectory)
                              .getChildFile ("beatgrab_" + juce::Uuid().toString());
        temp.createDirectory();
        struct Cleanup { juce::File dir; ~Cleanup() { dir.deleteRecursively(); } } cleanup { temp };

        const juce::StringArray args { tool ("yt-dlp.exe").getFullPathName(),
            "--ignore-config", "--encoding", "utf-8", "--no-playlist", "--newline", "--no-mtime",
            "--socket-timeout", "20",
            "--js-runtimes", "deno:" + tool ("deno.exe").getFullPathName(),
            "--ffmpeg-location", tool ("ffmpeg.exe").getParentDirectory().getFullPathName(),
            "-f", "bestaudio/best", "-x", "--audio-format", ext,
            "--audio-quality", mp3 ? "320K" : "0",
            "--windows-filenames", "--write-description",
            "-P", temp.getFullPathName(), "-o", "%(title).150B.%(ext)s",
            "--", url };

        const auto log = execute (args, [this, mp3] (const String& line)
        {
            if (line.startsWith ("[download]") && line.containsChar ('%'))
            {
                const auto pct = line.fromFirstOccurrenceOf ("]", false, false)
                                     .upToFirstOccurrenceOf ("%", false, false).trim().getDoubleValue();
                // описание тоже "скачивается", поэтому ждём строку с размером аудио
                if (line.contains ("MiB"))
                    update ([pct] (Snapshot& s) { s.progress = 0.85 * pct / 100.0;
                                                  s.status = "Downloading  " + String ((int) pct) + "%"; });
            }
            else if (line.startsWith ("[ExtractAudio]"))
                update ([mp3] (Snapshot& s) { s.progress = 0.88;
                                              s.status = mp3 ? "Converting to MP3..." : "Converting to WAV..."; });
        });
        if (threadShouldExit()) return;
        dataDir().createDirectory();
        dataDir().getChildFile ("last_log.txt").replaceWithText (log);

        const auto results = temp.findChildFiles (juce::File::findFiles, false, "*." + ext);
        if (results.isEmpty()) return fail (explain (log));

        const auto notes = temp.findChildFiles (juce::File::findFiles, false, "*.description");
        const auto description = notes.isEmpty() ? String() : notes.getReference (0).loadFileAsString();

        auto target = folder.getChildFile (results.getReference (0).getFileName());
        if (target.exists()) target = target.getNonexistentSibling();
        if (! results.getReference (0).moveFileTo (target)) return fail ("Can't save to the selected folder");

        runAnalysis (target, description);
    }

    void runAnalysis (const juce::File& file, const String& description)
    {
        update ([&] (Snapshot& s) { s.file = file; s.progress = 0.92; s.status = "Analysing BPM and key..."; });

        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr) return fail ("Can't read this audio file");

        // до 2 минут из середины, моно, пониженная вдвое частота
        const auto sr = reader->sampleRate;
        const auto len = (int) juce::jmin (reader->lengthInSamples, (juce::int64) (sr * 120.0));
        juce::AudioBuffer<float> audio (2, juce::jmax (2, len));
        audio.clear();
        reader->read (&audio, 0, len, (reader->lengthInSamples - len) / 2, true, true);

        std::vector<float> mono ((size_t) (len / 2));
        for (int i = 0; i < len / 2; ++i)
            mono[(size_t) i] = 0.25f * (audio.getSample (0, 2 * i) + audio.getSample (1, 2 * i)
                                        + audio.getSample (0, 2 * i + 1) + audio.getSample (1, 2 * i + 1));

        double bpm = analysis::detectBpm (mono, sr / 2.0);
        if (std::abs (bpm - std::round (bpm)) < 0.25) bpm = std::round (bpm);
        else bpm = std::round (bpm * 10.0) / 10.0;
        if (threadShouldExit()) return;
        const auto key = analysis::detectKey (mono, sr / 2.0);

        // то, что указал битмейкер, надёжнее анализа
        const auto tag = analysis::parseInfo (file.getFileNameWithoutExtension().toStdString(),
                                              description.toStdString());

        update ([&] (Snapshot& s)
        {
            s.bpmTagged = tag.bpm > 0;
            s.keyTagged = tag.root >= 0;
            s.bpm = s.bpmTagged ? tag.bpm : bpm;
            s.root = s.keyTagged ? tag.root : key.root;
            s.minor = s.keyTagged ? tag.minor : key.minor;
            s.unsure = ! s.keyTagged && key.margin < 0.05;
            s.tuning = key.root >= 0 ? 440.0 * std::pow (2.0, key.cents / 1200.0) : 0.0;
            s.busy = false;
            s.progress = 1.0;
            s.status = "Ready. Drag the beat into your playlist";
        });
    }

    void runTranspose()
    {
        if (! tool ("ffmpeg.exe").existsAsFile()) return fail ("Tools not found. Run setup_tools.bat first");
        const auto folder = saveFolder();
        if (! folder.createDirectory()) return fail ("Can't write to the selected folder");

        const bool mp3 = useMp3();
        const auto name = input.getFileNameWithoutExtension()
                          + " (" + (amount > 0 ? "+" : "") + String (amount) + " st)." + (mp3 ? "mp3" : "wav");
        auto target = folder.getChildFile (name);
        if (target.exists()) target = target.getNonexistentSibling();

        int sampleRate = 48000;
        {
            juce::AudioFormatManager formats;
            formats.registerBasicFormats();
            if (std::unique_ptr<juce::AudioFormatReader> r { formats.createReaderFor (input) })
                sampleRate = (int) r->sampleRate;
        }

        const double ratio = std::pow (2.0, amount / 12.0);
        auto convert = [&] (const String& filter)
        {
            juce::StringArray args { tool ("ffmpeg.exe").getFullPathName(), "-hide_banner", "-nostdin", "-y",
                                     "-i", input.getFullPathName(), "-vn", "-af", filter };
            if (mp3) args.addArray (juce::StringArray { "-c:a", "libmp3lame", "-b:a", "320k" });
            else     args.addArray (juce::StringArray { "-c:a", "pcm_s24le" });
            args.add (target.getFullPathName());
            return execute (args, [] (const String&) {});
        };

        // rubberband звучит лучше; если его нет в сборке ffmpeg, берём запасной способ
        auto log = convert ("rubberband=pitch=" + String (ratio, 8) + ":pitchq=quality");
        if (log.contains ("No such filter"))
            log = convert ("asetrate=" + String (juce::roundToInt (sampleRate * ratio))
                           + ",aresample=" + String (sampleRate) + ",atempo=" + String (1.0 / ratio, 8));
        if (threadShouldExit()) { target.deleteFile(); return; }

        if (target.getSize() < 1000)
        {
            dataDir().getChildFile ("last_log.txt").replaceWithText (log);
            return fail ("Transpose failed. See last_log.txt");
        }

        update ([&] (Snapshot& s)
        {
            s.shifted = target; s.shift = amount; s.busy = false; s.progress = 1.0;
            s.status = "Transposed copy is ready to drag";
        });
    }

    void runUpdate()
    {
        if (! toolsReady()) return fail ("Tools not found. Run setup_tools.bat first");
        const auto a = execute ({ tool ("yt-dlp.exe").getFullPathName(), "-U" }, [] (const String&) {});
        if (threadShouldExit()) return;
        const auto b = execute ({ tool ("deno.exe").getFullPathName(), "upgrade" }, [] (const String&) {});
        dataDir().getChildFile ("last_log.txt").replaceWithText (a + "\n" + b);
        if (a.contains ("ERROR") || b.containsIgnoreCase ("error:"))
            return fail ("Update failed. Close FL Studio and run setup_tools.bat");
        update ([] (Snapshot& s) { s.busy = false; s.progress = 1.0; s.status = "Tools are up to date"; });
    }

    template <typename Fn> void update (Fn fn) { const juce::ScopedLock l (lock); fn (state); }
    void fail (const String& message)
    {
        update ([&] (Snapshot& s) { s.status = message; s.busy = false; s.error = true; s.progress = 0.0; });
    }

    juce::CriticalSection lock;
    Snapshot state;
    Job job = Job::download;
    String url;
    juce::File input;
    int amount = 0;
};

//==============================================================================
class Processor : public juce::AudioProcessor
{
public:
    Processor() : AudioProcessor (BusesProperties()
                      .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                      .withOutput ("Output", juce::AudioChannelSet::stereo(), true)) {}

    Worker worker;

    const String getName() const override { return "LinkWave"; }
    void prepareToPlay (double, int) override {}
    void releaseResources() override {}
    void processBlock (juce::AudioBuffer<float>&, juce::MidiBuffer&) override {}   // звук проходит без изменений
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        const auto s = worker.get();
        juce::XmlElement x ("BeatGrab");
        x.setAttribute ("file", s.file.getFullPathName());
        x.setAttribute ("shifted", s.shifted.getFullPathName());
        x.setAttribute ("shift", s.shift);
        x.setAttribute ("bpm", s.bpm);
        x.setAttribute ("tuning", s.tuning);
        x.setAttribute ("root", s.root);
        x.setAttribute ("minor", s.minor);
        x.setAttribute ("bpmTagged", s.bpmTagged);
        x.setAttribute ("keyTagged", s.keyTagged);
        copyXmlToBinary (x, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (worker.isThreadRunning()) return;
        auto x = getXmlFromBinary (data, size);
        if (x == nullptr) return;
        auto path = [&] (const char* name)
        {
            const auto p = x->getStringAttribute (name);
            return juce::File::isAbsolutePath (p) ? juce::File (p) : juce::File();
        };
        Snapshot s;
        s.file = path ("file");
        s.shifted = path ("shifted");
        s.shift = x->getIntAttribute ("shift");
        s.bpm = x->getDoubleAttribute ("bpm");
        s.tuning = x->getDoubleAttribute ("tuning");
        s.root = x->getIntAttribute ("root", -1);
        s.minor = x->getBoolAttribute ("minor");
        s.bpmTagged = x->getBoolAttribute ("bpmTagged");
        s.keyTagged = x->getBoolAttribute ("keyTagged");
        if (s.file.existsAsFile()) s.status = "Beat restored from your project";
        worker.set (s);
    }
};

//==============================================================================
namespace theme
{
    const juce::Colour background { 0xff0e0814 }, card { 0xff1a1224 }, line { 0xff33274a },
        text { 0xfff6f0fd }, soft { 0xffd9cdf2 }, muted { 0xff988ca8 },
        accent { 0xffc9f26c }, glow { 0xff7a4fc4 }, error { 0xffff8a8a };

    enum Weight { regular, semibold, display };

    static juce::Font font (Weight w, float height, float spacing = 0.0f)
    {
        static const juce::Typeface::Ptr faces[3] = {
            juce::Typeface::createSystemTypefaceFor (fonts::regular, sizeof (fonts::regular)),
            juce::Typeface::createSystemTypefaceFor (fonts::semibold, sizeof (fonts::semibold)),
            juce::Typeface::createSystemTypefaceFor (fonts::display, sizeof (fonts::display)) };
        return juce::Font (juce::FontOptions (faces[w]).withHeight (height)).withExtraKerningFactor (spacing);
    }
}

class Style : public juce::LookAndFeel_V4
{
public:
    Style()
    {
        setColour (juce::TextEditor::backgroundColourId, theme::card);
        setColour (juce::TextEditor::textColourId, theme::text);
        setColour (juce::TextEditor::outlineColourId, theme::line);
        setColour (juce::TextEditor::focusedOutlineColourId, theme::accent);
        setColour (juce::TextEditor::highlightColourId, theme::glow);
        setColour (juce::CaretComponent::caretColourId, theme::accent);
        setColour (juce::PopupMenu::backgroundColourId, theme::card);
        setColour (juce::PopupMenu::textColourId, theme::text);
        setColour (juce::PopupMenu::highlightedBackgroundColourId, theme::line);
        setColour (juce::PopupMenu::highlightedTextColourId, theme::accent);
    }

    void fillTextEditorBackground (juce::Graphics& g, int w, int h, juce::TextEditor&) override
    {
        g.setColour (theme::card);
        g.fillRoundedRectangle (0.0f, 0.0f, (float) w, (float) h, 10.0f);
    }
    void drawTextEditorOutline (juce::Graphics& g, int w, int h, juce::TextEditor& e) override
    {
        g.setColour (e.hasKeyboardFocus (true) ? theme::accent : theme::line);
        g.drawRoundedRectangle (0.5f, 0.5f, (float) w - 1.0f, (float) h - 1.0f, 10.0f, 1.0f);
    }

    juce::Font getPopupMenuFont() override { return theme::font (theme::regular, 15.0f); }

    // кнопка с componentID "primary" залита акцентом, остальные с тонкой рамкой
    void drawButtonBackground (juce::Graphics& g, juce::Button& b, const juce::Colour&, bool over, bool down) override
    {
        const auto r = b.getLocalBounds().toFloat().reduced (0.5f);
        const bool primary = b.getComponentID() == "primary" || b.getToggleState();
        auto fill = primary ? theme::accent : theme::card;
        if (over) fill = fill.brighter (primary ? 0.25f : 0.12f);
        if (down) fill = fill.darker (0.2f);
        g.setColour (fill.withMultipliedAlpha (b.isEnabled() ? 1.0f : 0.35f));
        g.fillRoundedRectangle (r, 10.0f);
        if (! primary) { g.setColour (theme::line); g.drawRoundedRectangle (r, 10.0f, 1.0f); }
    }

    void drawButtonText (juce::Graphics& g, juce::TextButton& b, bool, bool) override
    {
        g.setFont (theme::font (theme::semibold, 14.0f));
        const auto colour = b.getComponentID() == "primary" || b.getToggleState() ? theme::background : theme::soft;
        g.setColour (colour.withMultipliedAlpha (b.isEnabled() ? 1.0f : 0.45f));
        g.drawText (b.getButtonText(), b.getLocalBounds(), juce::Justification::centred);
    }
};

// Плашка с файлом: тянешь её мышкой прямо на плейлист
class DragTile : public juce::Component
{
public:
    juce::File file;

    void paint (juce::Graphics& g) override
    {
        const bool ready = file.existsAsFile();
        const auto r = getLocalBounds().toFloat().reduced (1.0f);
        g.setColour (ready ? theme::glow.withAlpha (0.28f) : theme::card.withAlpha (0.5f));
        g.fillRoundedRectangle (r, 14.0f);
        g.setColour (ready ? theme::accent : theme::line);
        g.drawRoundedRectangle (r, 14.0f, ready ? 1.5f : 1.0f);

        auto area = getLocalBounds().reduced (18, 10);
        g.setFont (theme::font (theme::semibold, 11.0f, 0.18f));
        g.setColour (ready ? theme::accent : theme::muted);
        g.drawText (ready ? "DRAG INTO PLAYLIST" : "YOUR BEAT WILL APPEAR HERE",
                    ready ? area.removeFromTop (area.getHeight() / 2) : area,
                    ready ? juce::Justification::centredBottom : juce::Justification::centred);
        if (ready)
        {
            g.setFont (theme::font (theme::semibold, 15.0f));
            g.setColour (theme::text);
            g.drawText (file.getFileName(), area.withTrimmedTop (4), juce::Justification::centredTop);
        }
    }

    void mouseDown (const juce::MouseEvent&) override { dragging = false; }
    void mouseUp (const juce::MouseEvent&) override { dragging = false; }
    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (dragging || ! file.existsAsFile() || e.getDistanceFromDragStart() < 5) return;
        dragging = true;
        juce::DragAndDropContainer::performExternalDragDropOfFiles ({ file.getFullPathName() }, false, this);
    }

private:
    bool dragging = false;
};

//==============================================================================
class Editor : public juce::AudioProcessorEditor, public juce::FileDragAndDropTarget, private juce::Timer
{
public:
    explicit Editor (Processor& p) : AudioProcessorEditor (p), proc (p)
    {
        setLookAndFeel (&style);
        for (auto* c : std::initializer_list<juce::Component*> { &menu, &wav, &mp3, &link, &paste, &go, &change, &open,
                                                                &half, &twice, &down, &up, &make, &browse, &tile })
            addAndMakeVisible (c);

        go.setComponentID ("primary");
        link.setFont (theme::font (theme::regular, 15.0f));
        link.setTextToShowWhenEmpty ("YouTube link", theme::muted);
        link.setIndents (12, 0);
        link.setJustification (juce::Justification::centredLeft);
        link.onReturnKey = [this] { proc.worker.download (link.getText()); };
        paste.onClick = [this] { link.setText (juce::SystemClipboard::getTextFromClipboard().trim()); };
        go.onClick = [this] { proc.worker.download (link.getText()); };
        change.onClick = [this] { chooseFolder(); };
        open.onClick = [] { const auto f = saveFolder(); f.createDirectory(); f.startAsProcess(); };
        half.onClick = [this] { proc.worker.scaleBpm (0.5); };
        twice.onClick = [this] { proc.worker.scaleBpm (2.0); };
        down.onClick = [this] { semitones = juce::jmax (-12, semitones - 1); repaint(); timerCallback(); };
        up.onClick = [this] { semitones = juce::jmin (12, semitones + 1); repaint(); timerCallback(); };
        make.onClick = [this] { proc.worker.transpose (semitones); };
        browse.onClick = [this] { chooseFile(); };
        menu.onClick = [this] { showMenu(); };

        for (auto* b : { &wav, &mp3 })
        {
            b->setClickingTogglesState (true);
            b->setRadioGroupId (1);
        }
        (useMp3() ? mp3 : wav).setToggleState (true, juce::dontSendNotification);
        wav.onClick = [this] { if (wav.getToggleState()) setSetting ("format", "wav"); };
        mp3.onClick = [this] { if (mp3.getToggleState()) setSetting ("format", "mp3"); };

        folder = saveFolder();
        semitones = proc.worker.get().shift;
        setSize (600, 660);
        startTimerHz (15);
        timerCallback();
    }

    ~Editor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (theme::background);
        g.setGradientFill (juce::ColourGradient (theme::glow.withAlpha (0.22f), 300.0f, 300.0f,
                                                 theme::glow.withAlpha (0.0f), 300.0f, 660.0f, true));
        g.fillRect (getLocalBounds());

        label (g, "FL STUDIO  " + utf ("\xc2\xb7") + "  BEAT IMPORT", { 28, 22, 400, 14 }, theme::accent);
        g.setFont (theme::font (theme::display, 40.0f, -0.01f));
        g.setColour (theme::text);
        g.drawText ("LinkWave", 26, 40, 400, 44, juce::Justification::centredLeft);

        label (g, "SAVE TO", { 28, 140, 70, 30 }, theme::muted);
        g.setFont (theme::font (theme::regular, 13.0f));
        g.setColour (theme::soft);
        g.drawText (folder.getFullPathName(), 100, 140, 290, 30, juce::Justification::centredLeft);

        // полоса загрузки
        const juce::Rectangle<float> bar (28.0f, 186.0f, 544.0f, 6.0f);
        g.setColour (theme::line);
        g.fillRoundedRectangle (bar, 3.0f);
        g.setColour (shown.error ? theme::error : theme::accent);
        if (shown.progress < 0)
        {
            const float x = (float) (phase % 60) / 60.0f * (bar.getWidth() + 120.0f) - 120.0f;
            g.fillRoundedRectangle (bar.withX (bar.getX() + x).withWidth (120.0f).getIntersection (bar), 3.0f);
        }
        else if (shown.progress > 0)
            g.fillRoundedRectangle (bar.withWidth (bar.getWidth() * (float) shown.progress), 3.0f);

        g.setFont (theme::font (theme::regular, 13.0f));
        g.setColour (shown.error ? theme::error : theme::soft);
        g.drawText (shown.status, 28, 200, 544, 20, juce::Justification::centredLeft);

        const bool hasKey = shown.root >= 0;
        const int keyShift = shown.shifted.existsAsFile() ? shown.shift : 0;

        card (g, { 28, 234, 266, 168 });
        card (g, { 306, 234, 266, 168 });
        label (g, "BPM", { 46, 250, 80, 14 }, theme::muted);
        label (g, "KEY", { 324, 250, 80, 14 }, theme::muted);
        if (shown.bpm > 0) badge (g, shown.bpmTagged, { 156, 250, 120, 14 });
        if (hasKey && keyShift != 0)
            label (g, "TRANSPOSED", { 434, 250, 120, 14 }, theme::accent, juce::Justification::centredRight);
        else if (hasKey)
            badge (g, shown.keyTagged, { 434, 250, 120, 14 });

        big (g, bpmText (shown.bpm), { 46, 272, 230, 60 }, 52.0f);
        big (g, hasKey ? String (noteNames[(shown.root + keyShift + 24) % 12]) + (shown.minor ? "m" : "")
                       : utf ("\xe2\x80\x94"), { 324, 272, 230, 60 }, 52.0f);

        if (hasKey)
        {
            g.setFont (theme::font (theme::semibold, 14.0f));
            g.setColour (theme::soft);
            g.drawText (keyName (shown.root + keyShift, shown.minor) + (shown.unsure ? "  (check by ear)" : ""),
                        324, 336, 236, 20, juce::Justification::centredLeft);
            g.setFont (theme::font (theme::regular, 12.0f));
            g.setColour (theme::muted);
            g.drawText ("Relative: " + keyName (shown.root + keyShift + (shown.minor ? 3 : 9), ! shown.minor),
                        324, 358, 236, 16, juce::Justification::centredLeft);
            if (shown.tuning > 0)
                g.drawText ("Tuning: " + String (shown.tuning, 1) + " Hz", 324, 376, 236, 16,
                            juce::Justification::centredLeft);
        }

        card (g, { 28, 414, 544, 60 });
        label (g, "TRANSPOSE", { 46, 414, 110, 60 }, theme::muted);
        big (g, (semitones > 0 ? "+" : "") + String (semitones), { 206, 414, 60, 60 }, 26.0f,
             juce::Justification::centred);
        g.setFont (theme::font (theme::regular, 13.0f));
        g.setColour (theme::soft);
        if (shown.root >= 0)
            g.drawText (utf ("\xe2\x86\x92 ") + keyName (shown.root + semitones, shown.minor),
                        318, 414, 110, 60, juce::Justification::centredLeft);

        g.setFont (theme::font (theme::regular, 12.0f));
        g.setColour (theme::muted);
        g.drawText ("Already have a beat? Drop it on this window", 28, 612, 400, 32,
                    juce::Justification::centredLeft);

        if (hovering)
        {
            g.setColour (theme::accent);
            g.drawRoundedRectangle (getLocalBounds().toFloat().reduced (6.0f), 14.0f, 2.0f);
        }
    }

    void resized() override
    {
        menu.setBounds (500, 28, 72, 32);
        wav.setBounds (300, 28, 72, 32);
        mp3.setBounds (378, 28, 72, 32);
        link.setBounds (28, 94, 336, 40);
        paste.setBounds (372, 94, 84, 40);
        go.setBounds (464, 94, 108, 40);
        change.setBounds (398, 141, 90, 28);
        open.setBounds (496, 141, 76, 28);
        half.setBounds (46, 354, 56, 30);
        twice.setBounds (110, 354, 56, 30);
        down.setBounds (166, 427, 36, 34);
        up.setBounds (270, 427, 36, 34);
        make.setBounds (436, 427, 120, 34);
        tile.setBounds (28, 488, 544, 112);
        browse.setBounds (464, 612, 108, 32);
    }

    bool isInterestedInFileDrag (const juce::StringArray& files) override
    {
        const juce::File f (files[0]);
        const auto s = proc.worker.get();
        return isAudio (f) && f != s.file && f != s.shifted && ! s.busy;   // свою же плашку не принимаем
    }
    void fileDragEnter (const juce::StringArray&, int, int) override { hovering = true; repaint(); }
    void fileDragExit (const juce::StringArray&) override { hovering = false; repaint(); }
    void filesDropped (const juce::StringArray& files, int, int) override
    {
        hovering = false;
        semitones = 0;
        proc.worker.analyseFile (juce::File (files[0]));
    }

private:
    static void card (juce::Graphics& g, juce::Rectangle<int> r)
    {
        g.setColour (theme::card);
        g.fillRoundedRectangle (r.toFloat(), 14.0f);
    }
    static void label (juce::Graphics& g, const String& t, juce::Rectangle<int> r, juce::Colour c,
                       juce::Justification j = juce::Justification::centredLeft)
    {
        g.setFont (theme::font (theme::semibold, 11.0f, 0.18f));
        g.setColour (c);
        g.drawText (t, r, j);
    }
    static void badge (juce::Graphics& g, bool tagged, juce::Rectangle<int> r)
    {
        label (g, tagged ? "FROM PRODUCER" : "ANALYSED", r, tagged ? theme::accent : theme::muted,
               juce::Justification::centredRight);
    }
    static void big (juce::Graphics& g, const String& t, juce::Rectangle<int> r, float size,
                     juce::Justification j = juce::Justification::centredLeft)
    {
        g.setFont (theme::font (theme::display, size, -0.01f));
        g.setColour (theme::text);
        g.drawText (t, r, j);
    }

    void chooseFolder()
    {
        chooser = std::make_unique<juce::FileChooser> ("Choose where to save beats", saveFolder());
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectDirectories,
                              [safe = juce::Component::SafePointer<Editor> (this)] (const juce::FileChooser& fc)
        {
            const auto result = fc.getResult();
            if (safe == nullptr || ! result.isDirectory()) return;
            setSaveFolder (result);
            safe->folder = result;
            safe->repaint();
        });
    }

    void chooseFile()
    {
        chooser = std::make_unique<juce::FileChooser> ("Choose a beat to analyse", saveFolder(),
                                                       "*.wav;*.mp3;*.flac;*.aif;*.aiff;*.ogg");
        chooser->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                              [safe = juce::Component::SafePointer<Editor> (this)] (const juce::FileChooser& fc)
        {
            const auto result = fc.getResult();
            if (safe == nullptr || ! result.existsAsFile()) return;
            safe->semitones = 0;
            safe->proc.worker.analyseFile (result);
        });
    }

    // Update tools спрятан в меню, чтобы не нажать случайно
    void showMenu()
    {
        juce::PopupMenu m;
        m.setLookAndFeel (&style);
        m.addItem (1, "Update tools", ! proc.worker.get().busy);
        m.addItem (2, "Open last log", dataDir().getChildFile ("last_log.txt").existsAsFile());
        m.showMenuAsync (juce::PopupMenu::Options().withTargetComponent (menu).withParentComponent (this),
                         [safe = juce::Component::SafePointer<Editor> (this)] (int choice)
        {
            if (safe == nullptr) return;
            if (choice == 1) safe->proc.worker.updateTools();
            if (choice == 2) dataDir().getChildFile ("last_log.txt").startAsProcess();
        });
    }

    void timerCallback() override
    {
        shown = proc.worker.get();
        ++phase;
        if (shown.file == juce::File() && shown.busy) semitones = 0;   // новый бит
        const bool idle = ! shown.busy, ready = shown.file.existsAsFile();
        go.setEnabled (idle);
        wav.setEnabled (idle);
        mp3.setEnabled (idle);
        browse.setEnabled (idle);
        half.setEnabled (idle && shown.bpm > 0);
        twice.setEnabled (idle && shown.bpm > 0);
        down.setEnabled (idle && ready);
        up.setEnabled (idle && ready);
        make.setEnabled (idle && ready && semitones != 0);

        auto f = shown.busy ? juce::File() : (shown.shifted.existsAsFile() ? shown.shifted : shown.file);
        if (tile.file != f) { tile.file = f; tile.repaint(); }
        repaint();
    }

    Processor& proc;
    Style style;
    Snapshot shown;
    juce::File folder;
    juce::TextEditor link;
    juce::TextButton menu { "Menu" }, wav { "WAV" }, mp3 { "MP3" }, paste { "Paste" }, go { "Download" }, change { "Change" }, open { "Open" },
                     half { utf ("\xc3\xb7 2") }, twice { utf ("\xc3\x97 2") }, down { utf ("\xe2\x88\x92") },
                     up { "+" }, make { "Create copy" }, browse { "Open file" };
    DragTile tile;
    std::unique_ptr<juce::FileChooser> chooser;
    int semitones = 0, phase = 0;
    bool hovering = false;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
