#include <juce_audio_utils/juce_audio_utils.h>
#include "Analysis.h"

static juce::String ru (const char* s) { return juce::String::fromUTF8 (s); }

static juce::File dataDir()
{
    return juce::File::getSpecialLocation (juce::File::userApplicationDataDirectory).getChildFile ("BeatGrab");
}

static juce::File beatsDir()
{
    return juce::File::getSpecialLocation (juce::File::userMusicDirectory).getChildFile ("BeatGrab");
}

struct Snapshot
{
    juce::String status, keyText, relativeText, tuningText;
    juce::File file;
    double bpm = 0.0;
    bool busy = false;
};

// Скачивание и анализ идут в фоне, чтобы FL Studio не зависала.
class Worker : public juce::Thread
{
public:
    Worker() : juce::Thread ("BeatGrab worker") { state.status = ru ("Вставь ссылку и нажми «Скачать»"); }
    ~Worker() override { stopThread (30000); }

    Snapshot get() const { const juce::ScopedLock l (lock); return state; }
    void set (const Snapshot& s) { const juce::ScopedLock l (lock); state = s; }

    void download (const juce::String& link)
    {
        if (isThreadRunning()) return;
        const auto u = link.trim();
        const auto host = juce::URL (u).getDomain().toLowerCase();
        const bool ok = u.startsWithIgnoreCase ("https://")
                        && (host == "youtu.be" || host == "youtube.com" || host.endsWith (".youtube.com"));
        if (! ok) { setStatus (ru ("Нужна ссылка вида https://youtube.com/... или https://youtu.be/...")); return; }
        url = u;
        update ([] (Snapshot& s) { s = {}; s.busy = true; s.status = ru ("Скачиваю..."); });
        startThread();
    }

    void scaleBpm (double k) { update ([k] (Snapshot& s) { s.bpm *= k; }); }

    void run() override
    {
        const auto bin = dataDir().getChildFile ("bin");
        const auto ytdlp = bin.getChildFile ("yt-dlp.exe");
        const auto deno = bin.getChildFile ("deno.exe");
        if (! ytdlp.existsAsFile() || ! deno.existsAsFile() || ! bin.getChildFile ("ffmpeg.exe").existsAsFile())
            return fail (ru ("Не найдены инструменты. Запусти setup_tools.bat"));

        const auto job = beatsDir().getChildFile (juce::Time::getCurrentTime().formatted ("%Y%m%d_%H%M%S"));
        if (! job.createDirectory()) return fail (ru ("Не могу создать папку в «Музыке»"));

        juce::StringArray args { ytdlp.getFullPathName(),
            "--ignore-config", "--encoding", "utf-8", "--no-playlist", "--newline", "--socket-timeout", "20",
            "--js-runtimes", "deno:" + deno.getFullPathName(),
            "--ffmpeg-location", bin.getFullPathName(),
            "-f", "bestaudio/best", "-x", "--audio-format", "wav",
            "--windows-filenames", "--write-description",
            "-o", job.getChildFile ("%(title).150B.%(ext)s").getFullPathName(),
            "--", url };

        juce::ChildProcess proc;
        if (! proc.start (args)) return fail (ru ("Не удалось запустить yt-dlp"));

        juce::MemoryOutputStream log;
        char buf[64];
        for (;;)
        {
            const int n = proc.readProcessOutput (buf, (int) sizeof (buf));
            if (threadShouldExit()) { proc.kill(); return; }
            if (n <= 0) break;
            log.write (buf, (size_t) n);
            const auto text = log.toUTF8();
            const int at = text.lastIndexOf ("[download]");
            if (at >= 0) setStatus (text.substring (at).upToFirstOccurrenceOf ("\n", false, false).trim());
        }
        proc.waitForProcessToFinish (10000);
        dataDir().getChildFile ("last_log.txt").replaceWithText (log.toUTF8());

        const auto files = job.findChildFiles (juce::File::findFiles, false, "*.wav");
        if (files.isEmpty())
            return fail (ru ("Не скачалось. Запусти setup_tools.bat ещё раз (обновит yt-dlp). Лог: %APPDATA%\\BeatGrab\\last_log.txt"));

        const auto file = files.getReference (0);
        update ([&] (Snapshot& s) { s.file = file; s.status = ru ("Анализирую BPM и тональность..."); });
        analyse (file);
    }

private:
    void analyse (const juce::File& file)
    {
        juce::AudioFormatManager formats;
        formats.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (reader == nullptr) return fail (ru ("Файл скачан, но не читается"));

        // берём до 2 минут из середины, сводим в моно, понижаем частоту вдвое
        const auto sr = reader->sampleRate;
        const auto want = (juce::int64) (sr * 120.0);
        const auto len = (int) juce::jmin (reader->lengthInSamples, want);
        const auto start = (reader->lengthInSamples - len) / 2;
        juce::AudioBuffer<float> audio (2, len);
        reader->read (&audio, 0, len, start, true, true);

        std::vector<float> mono ((size_t) (len / 2));
        for (int i = 0; i < len / 2; ++i)
            mono[(size_t) i] = 0.25f * (audio.getSample (0, 2 * i) + audio.getSample (1, 2 * i)
                                        + audio.getSample (0, 2 * i + 1) + audio.getSample (1, 2 * i + 1));

        const double bpm = analysis::detectBpm (mono, sr / 2.0);
        if (threadShouldExit()) return;
        const auto key = analysis::detectKey (mono, sr / 2.0);

        static const char* names[12] = { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" };

        // то, что написал битмейкер в названии или описании, надёжнее анализа
        const auto notes = file.getParentDirectory().findChildFiles (juce::File::findFiles, false, "*.description");
        const auto description = notes.isEmpty() ? juce::String() : notes.getReference (0).loadFileAsString();
        const auto title = analysis::parseInfo (file.getFileNameWithoutExtension().toStdString(),
                                                description.toStdString());

        update ([&] (Snapshot& s)
        {
            auto shown = key;
            if (title.root >= 0) { shown.root = title.root; shown.minor = title.minor; shown.margin = 1.0; }
            s.bpm = title.bpm > 0 ? title.bpm : bpm;
            if (shown.root >= 0)
            {
                s.keyText = juce::String (names[shown.root]) + (shown.minor ? " minor" : " major");
                const int rel = (shown.root + (shown.minor ? 3 : 9)) % 12;
                s.relativeText = ru ("Параллельная (те же ноты): ") + names[rel] + (shown.minor ? " major" : " minor");
                if (shown.margin < 0.05) s.relativeText << ru ("  · проверь на слух");
                s.tuningText = ru ("Строй бита: ") + juce::String (440.0 * std::pow (2.0, key.cents / 1200.0), 1) + ru (" Гц");
            }
            s.busy = false;
            s.status = ru ("Готово. BPM: ") + ru (title.bpm > 0 ? "от битмейкера" : "анализ")
                       + ru (", key: ") + ru (title.root >= 0 ? "от битмейкера" : "анализ");
        });
    }

    template <typename Fn> void update (Fn fn) { const juce::ScopedLock l (lock); fn (state); }
    void setStatus (const juce::String& t) { update ([&] (Snapshot& s) { s.status = t; }); }
    void fail (const juce::String& t) { update ([&] (Snapshot& s) { s.status = t; s.busy = false; }); }

    juce::CriticalSection lock;
    Snapshot state;
    juce::String url;
};

class Processor : public juce::AudioProcessor
{
public:
    Processor() : AudioProcessor (BusesProperties()
                      .withInput ("Input", juce::AudioChannelSet::stereo(), true)
                      .withOutput ("Output", juce::AudioChannelSet::stereo(), true)) {}

    Worker worker;

    const juce::String getName() const override { return "BeatGrab"; }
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
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    // BPM, key и путь к файлу сохраняются вместе с проектом
    void getStateInformation (juce::MemoryBlock& dest) override
    {
        const auto s = worker.get();
        juce::XmlElement x ("BeatGrab");
        x.setAttribute ("file", s.file.getFullPathName());
        x.setAttribute ("bpm", s.bpm);
        x.setAttribute ("key", s.keyText);
        x.setAttribute ("relative", s.relativeText);
        x.setAttribute ("tuning", s.tuningText);
        copyXmlToBinary (x, dest);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (worker.isThreadRunning()) return;
        if (auto x = getXmlFromBinary (data, size))
        {
            Snapshot s;
            const auto path = x->getStringAttribute ("file");
            if (juce::File::isAbsolutePath (path)) s.file = juce::File (path);
            s.bpm = x->getDoubleAttribute ("bpm");
            s.keyText = x->getStringAttribute ("key");
            s.relativeText = x->getStringAttribute ("relative");
            s.tuningText = x->getStringAttribute ("tuning");
            s.status = s.file.existsAsFile() ? ru ("Бит из проекта загружен") : ru ("Вставь ссылку и нажми «Скачать»");
            worker.set (s);
        }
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
        g.setColour (ready ? juce::Colour (0xff2e7d5b) : juce::Colour (0xff2a2a2e));
        g.fillRoundedRectangle (getLocalBounds().toFloat(), 8.0f);
        g.setColour (juce::Colours::white);
        g.setFont (15.0f);
        g.drawFittedText (ready ? ru ("Перетащи на плейлист:  ") + file.getFileName() : ru ("Здесь появится бит"),
                          getLocalBounds().reduced (10), juce::Justification::centred, 2);
    }

    void mouseDrag (const juce::MouseEvent& e) override
    {
        if (dragging || ! file.existsAsFile() || e.getDistanceFromDragStart() < 5) return;
        dragging = true;
        juce::DragAndDropContainer::performExternalDragDropOfFiles ({ file.getFullPathName() }, false, this);
    }

    void mouseUp (const juce::MouseEvent&) override { dragging = false; }
    void mouseDown (const juce::MouseEvent&) override { dragging = false; }

private:
    bool dragging = false;
};

class Editor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit Editor (Processor& p) : AudioProcessorEditor (p), proc (p)
    {
        for (auto* c : std::initializer_list<juce::Component*> { &link, &paste, &go, &status, &bpm, &key,
                                                                &relative, &tuning, &half, &twice, &folder, &tile })
            addAndMakeVisible (c);

        link.setTextToShowWhenEmpty (ru ("Ссылка на YouTube"), juce::Colours::grey);
        link.onReturnKey = [this] { proc.worker.download (link.getText()); };
        paste.onClick = [this] { link.setText (juce::SystemClipboard::getTextFromClipboard().trim()); };
        go.onClick = [this] { proc.worker.download (link.getText()); };
        half.onClick = [this] { proc.worker.scaleBpm (0.5); };
        twice.onClick = [this] { proc.worker.scaleBpm (2.0); };
        folder.onClick = [] { beatsDir().createDirectory(); beatsDir().startAsProcess(); };

        for (auto* l : { &bpm, &key })
        {
            l->setFont (juce::Font (juce::FontOptions (28.0f, juce::Font::bold)));
            l->setJustificationType (juce::Justification::centred);
        }
        for (auto* l : { &status, &relative, &tuning }) l->setJustificationType (juce::Justification::centred);

        setSize (520, 330);
        startTimerHz (10);
        timerCallback();
    }

    void paint (juce::Graphics& g) override { g.fillAll (juce::Colour (0xff17171a)); }

    void resized() override
    {
        auto r = getLocalBounds().reduced (14);
        auto top = r.removeFromTop (32);
        go.setBounds (top.removeFromRight (90));
        top.removeFromRight (6);
        paste.setBounds (top.removeFromRight (90));
        top.removeFromRight (6);
        link.setBounds (top);
        status.setBounds (r.removeFromTop (34));
        auto values = r.removeFromTop (48);
        bpm.setBounds (values.removeFromLeft (values.getWidth() / 2));
        key.setBounds (values);
        relative.setBounds (r.removeFromTop (22));
        tuning.setBounds (r.removeFromTop (22));
        auto buttons = r.removeFromTop (34).reduced (0, 4);
        half.setBounds (buttons.removeFromLeft (90));
        buttons.removeFromLeft (6);
        twice.setBounds (buttons.removeFromLeft (90));
        folder.setBounds (buttons.removeFromRight (140));
        r.removeFromTop (8);
        tile.setBounds (r);
    }

private:
    void timerCallback() override
    {
        const auto s = proc.worker.get();
        status.setText (s.status, juce::dontSendNotification);
        bpm.setText ("BPM: " + (s.bpm > 0 ? juce::String (s.bpm, 1) : juce::String ("--")), juce::dontSendNotification);
        key.setText (s.keyText.isNotEmpty() ? s.keyText : juce::String ("Key: --"), juce::dontSendNotification);
        relative.setText (s.relativeText, juce::dontSendNotification);
        tuning.setText (s.tuningText, juce::dontSendNotification);
        go.setEnabled (! s.busy);
        const auto f = s.busy ? juce::File() : s.file;
        if (tile.file != f) { tile.file = f; tile.repaint(); }
    }

    Processor& proc;
    juce::TextEditor link;
    juce::TextButton paste { ru ("Вставить") }, go { ru ("Скачать") }, half { "BPM / 2" }, twice { "BPM x 2" },
                     folder { ru ("Папка с битами") };
    juce::Label status, bpm, key, relative, tuning;
    DragTile tile;
};

juce::AudioProcessorEditor* Processor::createEditor() { return new Editor (*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor(); }
