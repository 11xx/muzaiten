#include "ui/KeybindCatalog.h"

#include "ui/FileExplorerKeybindings.h"
#include "ui/MainPanelKeybindings.h"
#include "ui/QueueKeybindings.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>

namespace {

QVector<KeyActionInfo> queueActions()
{
    using namespace QueueAction;
    const QString navigation = QStringLiteral("Navigation");
    const QString playback = QStringLiteral("Playback");
    const QString editing = QStringLiteral("Editing the queue");
    const QString search = QStringLiteral("Search");
    const QString elsewhere = QStringLiteral("Find elsewhere");
    return {
        {QString::fromLatin1(MoveDown), QStringLiteral("Move down"), navigation},
        {QString::fromLatin1(MoveUp), QStringLiteral("Move up"), navigation},
        {QString::fromLatin1(PageDown), QStringLiteral("Page down"), navigation},
        {QString::fromLatin1(PageUp), QStringLiteral("Page up"), navigation},
        {QString::fromLatin1(JumpPlaying), QStringLiteral("Jump to the playing track"), navigation},
        {QString::fromLatin1(PlaySelected), QStringLiteral("Play selected"), playback},
        {QString::fromLatin1(MoveItemDown), QStringLiteral("Move item down"), editing},
        {QString::fromLatin1(MoveItemUp), QStringLiteral("Move item up"), editing},
        {QString::fromLatin1(MoveItemTop), QStringLiteral("Move selection to top"), editing},
        {QString::fromLatin1(MoveItemBottom), QStringLiteral("Move selection to bottom"), editing},
        {QString::fromLatin1(PromoteToPlayNext), QStringLiteral("Move selection after playing"), editing},
        {QString::fromLatin1(CutSelected), QStringLiteral("Cut selected tracks"), editing},
        {QString::fromLatin1(CopySelected), QStringLiteral("Copy selected tracks"), editing},
        {QString::fromLatin1(PasteTracks), QStringLiteral("Paste tracks"), editing},
        {QString::fromLatin1(DeduplicateQueue), QStringLiteral("Remove duplicates"), editing},
        {QString::fromLatin1(UndoEdit), QStringLiteral("Undo queue edit"), editing},
        {QString::fromLatin1(RedoEdit), QStringLiteral("Redo queue edit"), editing},
        {QString::fromLatin1(RemoveSelected), QStringLiteral("Remove selected"), editing},
        {QString::fromLatin1(ClearQueue), QStringLiteral("Clear the queue"), editing},
        {QString::fromLatin1(ClearPlayNext), QStringLiteral("Clear play-next priority"), editing},
        {QString::fromLatin1(AddToPlaylist), QStringLiteral("Add to playlist"), editing},
        {QString::fromLatin1(Search), QStringLiteral("Search the queue"), search},
        {QString::fromLatin1(SearchNext), QStringLiteral("Next match"), search},
        {QString::fromLatin1(SearchPrevious), QStringLiteral("Previous match"), search},
        {QString::fromLatin1(Escape), QStringLiteral("Close search"), search},
        {QString::fromLatin1(FindLibrary), QStringLiteral("Find in library"), elsewhere},
        {QString::fromLatin1(FindFile), QStringLiteral("Show in file explorer"), elsewhere},
    };
}

QVector<KeyActionInfo> libraryActions()
{
    using namespace MainPanelAction;
    const QString navigation = QStringLiteral("Navigation");
    const QString panels = QStringLiteral("Panels");
    const QString playback = QStringLiteral("Playback and queue");
    const QString marking = QStringLiteral("Marking");
    const QString search = QStringLiteral("Search");
    return {
        {QString::fromLatin1(MoveDown), QStringLiteral("Move down"), navigation},
        {QString::fromLatin1(MoveUp), QStringLiteral("Move up"), navigation},
        {QString::fromLatin1(PageDown), QStringLiteral("Page down"), navigation},
        {QString::fromLatin1(PageUp), QStringLiteral("Page up"), navigation},
        {QString::fromLatin1(FocusPrevious), QStringLiteral("Previous panel"), panels},
        {QString::fromLatin1(FocusNext), QStringLiteral("Next panel"), panels},
        {QString::fromLatin1(FocusQueue), QStringLiteral("Go to the queue"), panels},
        {QString::fromLatin1(FocusTracks), QStringLiteral("Go to tracks"), panels},
        {QString::fromLatin1(Activate), QStringLiteral("Open or narrow to the selection"), panels},
        {QString::fromLatin1(PlayNow), QStringLiteral("Play now"), playback},
        {QString::fromLatin1(AddToQueue), QStringLiteral("Add to queue"), playback},
        {QString::fromLatin1(PlayNext), QStringLiteral("Play next"), playback},
        {QString::fromLatin1(AddToPlaylist), QStringLiteral("Add to playlist"), playback},
        {QString::fromLatin1(MoveItemDown), QStringLiteral("Move queue item down"), playback},
        {QString::fromLatin1(MoveItemUp), QStringLiteral("Move queue item up"), playback},
        {QString::fromLatin1(Mark), QStringLiteral("Mark"), marking},
        {QString::fromLatin1(MarkAll), QStringLiteral("Mark all"), marking},
        {QString::fromLatin1(Unmark), QStringLiteral("Unmark"), marking},
        {QString::fromLatin1(UnmarkAll), QStringLiteral("Unmark all"), marking},
        {QString::fromLatin1(Search), QStringLiteral("Search this panel"), search},
        {QString::fromLatin1(SearchNext), QStringLiteral("Next match"), search},
        {QString::fromLatin1(SearchPrevious), QStringLiteral("Previous match"), search},
        {QString::fromLatin1(Escape), QStringLiteral("Close search or clear narrowing"), search},
    };
}

QVector<KeyActionInfo> explorerActions()
{
    using namespace ExplorerAction;
    const QString navigation = QStringLiteral("Navigation");
    const QString folders = QStringLiteral("Directories");
    const QString playback = QStringLiteral("Playback and queue");
    const QString library = QStringLiteral("Library");
    return {
        {QString::fromLatin1(MoveDown), QStringLiteral("Move down"), navigation},
        {QString::fromLatin1(MoveUp), QStringLiteral("Move up"), navigation},
        {QString::fromLatin1(PageDown), QStringLiteral("Page down"), navigation},
        {QString::fromLatin1(PageUp), QStringLiteral("Page up"), navigation},
        {QString::fromLatin1(ScrollToTop), QStringLiteral("Go to the top"), navigation},
        {QString::fromLatin1(ScrollToBottom), QStringLiteral("Go to the bottom"), navigation},
        {QString::fromLatin1(NavigateIn), QStringLiteral("Open directory"), folders},
        {QString::fromLatin1(NavigateUp), QStringLiteral("Parent directory"), folders},
        {QString::fromLatin1(Escape), QStringLiteral("Leave directory"), folders},
        {QString::fromLatin1(GoHome), QStringLiteral("Home directory"), folders},
        {QString::fromLatin1(GoToStart), QStringLiteral("Starting directory"), folders},
        {QString::fromLatin1(PlaySelected), QStringLiteral("Play selected"), playback},
        {QString::fromLatin1(AddToQueue), QStringLiteral("Add to queue"), playback},
        {QString::fromLatin1(PlayNext), QStringLiteral("Play next"), playback},
        {QString::fromLatin1(AddToPlaylist), QStringLiteral("Add to playlist"), playback},
        {QString::fromLatin1(ImportDirectory), QStringLiteral("Import directory"), library},
        {QString::fromLatin1(FindFile), QStringLiteral("Find the file"), library},
    };
}

QVector<KeyActionInfo> navigationActions()
{
    using namespace NavigationAction;
    const QString views = QStringLiteral("Views");
    const QString extensions = QStringLiteral("Extensions");
    return {
        {QString::fromLatin1(OpenQueue), QStringLiteral("Queue (again reveals playing track)"), views},
        {QString::fromLatin1(OpenLibrary), QStringLiteral("Library (toggles panels and music explorer)"), views},
        {QString::fromLatin1(OpenPlaylists), QStringLiteral("Playlists"), views},
        {QString::fromLatin1(OpenSearch), QStringLiteral("Search (again refreshes)"), views},
        {QString::fromLatin1(OpenFiles), QStringLiteral("Files (toggles library and free-roam explorer)"), views},
        {QString::fromLatin1(OpenHistory), QStringLiteral("Listening history"), views},
        {QString::fromLatin1(OpenExtensions), QStringLiteral("Active extension catalogue"), extensions},
    };
}

QVector<KeyBindingProfile> defaultNavigationKeyBindingProfiles()
{
    using namespace NavigationAction;
    KeyBindingMap defaults;
    defaults.insert(QKeySequence(QStringLiteral("1")), QString::fromLatin1(OpenQueue));
    defaults.insert(QKeySequence(QStringLiteral("2")), QString::fromLatin1(OpenLibrary));
    defaults.insert(QKeySequence(QStringLiteral("3")), QString::fromLatin1(OpenPlaylists));
    defaults.insert(QKeySequence(QStringLiteral("4")), QString::fromLatin1(OpenSearch));
    defaults.insert(QKeySequence(QStringLiteral("5")), QString::fromLatin1(OpenFiles));
    return {
        {QStringLiteral("default"), QStringLiteral("Default"), QString(), defaults},
    };
}

QVector<KeyBindingScope> buildScopes()
{
    return {
        {QString::fromLatin1(KeyBindingScopeId::Navigation), QStringLiteral("Navigation"),
         QStringLiteral("navigation.keyBindingOverrides"), navigationActions(), defaultNavigationKeyBindingProfiles(),
         QStringLiteral("default")},
        {QString::fromLatin1(KeyBindingScopeId::Queue), QStringLiteral("Queue"),
         QStringLiteral("queueScreen.keyBindingOverrides"), queueActions(), defaultQueueKeyBindingProfiles(),
         defaultQueueKeyBindingProfileName()},
        {QString::fromLatin1(KeyBindingScopeId::Library), QStringLiteral("Library"),
         QStringLiteral("mainPanel.keyBindingOverrides"), libraryActions(), defaultMainPanelKeyBindingProfiles(),
         defaultMainPanelKeyBindingProfileName()},
        {QString::fromLatin1(KeyBindingScopeId::Explorer), QStringLiteral("File explorer"),
         QStringLiteral("fileExplorer.keyBindingOverrides"), explorerActions(), defaultKeyBindingProfiles(),
         QStringLiteral("vim")},
    };
}

// Punctuation a layout may report with Shift held. Letters, digits and Space
// keep Shift, since Shift+N and Shift+Space are distinct keys.
bool isShiftedSymbol(int key)
{
    return (key >= Qt::Key_Exclam && key <= Qt::Key_Slash) || (key >= Qt::Key_Colon && key <= Qt::Key_At)
        || (key >= Qt::Key_BracketLeft && key <= Qt::Key_QuoteLeft)
        || (key >= Qt::Key_BraceLeft && key <= Qt::Key_AsciiTilde);
}

} // namespace

const QVector<KeyBindingScope> &editableKeyBindingScopes()
{
    static const QVector<KeyBindingScope> scopes = buildScopes();
    return scopes;
}

const KeyBindingScope *keyBindingScope(const QString &id)
{
    for (const KeyBindingScope &scope : editableKeyBindingScopes()) {
        if (scope.id == id) {
            return &scope;
        }
    }
    return nullptr;
}

QString keyActionLabel(const KeyBindingScope &scope, const QString &action)
{
    for (const KeyActionInfo &info : scope.actions) {
        if (info.id == action) {
            return info.label;
        }
    }
    return action;
}

KeyBindingMap presetBindings(const KeyBindingScope &scope, const QString &presetName)
{
    for (const KeyBindingProfile &preset : scope.presets) {
        if (preset.name == presetName) {
            return preset.bindings;
        }
    }
    for (const KeyBindingProfile &preset : scope.presets) {
        if (preset.name == scope.defaultPreset) {
            return preset.bindings;
        }
    }
    return {};
}

KeyBindingMap applyKeyBindingOverrides(const KeyBindingMap &preset, const KeyBindingOverrides &overrides)
{
    KeyBindingMap result;
    for (auto it = preset.cbegin(); it != preset.cend(); ++it) {
        if (!overrides.contains(it.value())) {
            result.insert(normalizedKey(it.key()), it.value());
        }
    }
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) {
        for (const QKeySequence &key : it.value()) {
            if (!key.isEmpty()) {
                result.insert(normalizedKey(key), it.key());
            }
        }
    }
    return result;
}

QList<QKeySequence> keysForAction(const KeyBindingMap &bindings, const QString &action)
{
    QList<QKeySequence> keys;
    for (auto it = bindings.cbegin(); it != bindings.cend(); ++it) {
        if (it.value() == action) {
            keys.push_back(it.key());
        }
    }
    return keys;
}

ResolvedKeyBindings resolveKeyBindings(const KeyBindingMap &preset, const KeyBindingOverrides &overrides)
{
    ResolvedKeyBindings resolved;
    resolved.bindings = applyKeyBindingOverrides(preset, overrides);
    KeyBindingMap normalizedPreset;
    for (auto it = preset.cbegin(); it != preset.cend(); ++it) {
        normalizedPreset.insert(normalizedKey(it.key()), it.value());
    }
    for (auto it = resolved.bindings.cbegin(); it != resolved.bindings.cend(); ++it) {
        if (normalizedPreset.value(it.key()) != it.value()) {
            resolved.userKeys.insert(it.key());
        }
    }
    for (auto it = normalizedPreset.cbegin(); it != normalizedPreset.cend(); ++it) {
        if (!resolved.bindings.contains(it.key())) {
            resolved.removedKeys.insert(it.key());
        }
    }
    return resolved;
}

bool isTextKey(const QKeySequence &key)
{
    if (key.count() != 1) {
        return false;
    }
    const QKeyCombination combination = key[0];
    const Qt::KeyboardModifiers modifiers = combination.keyboardModifiers() & ~Qt::ShiftModifier;
    const int code = combination.key();
    return modifiers == Qt::NoModifier && ((code >= Qt::Key_Space && code <= Qt::Key_AsciiTilde) || code >= 0xa0)
        && code < Qt::Key_Escape;
}

QString keyBindingOverridesToJson(const KeyBindingOverrides &overrides)
{
    QJsonObject object;
    for (auto it = overrides.cbegin(); it != overrides.cend(); ++it) {
        QJsonArray keys;
        for (const QKeySequence &key : it.value()) {
            keys.append(key.toString(QKeySequence::PortableText));
        }
        object.insert(it.key(), keys);
    }
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

QString navigationExtensionActionId(const QString &extensionId)
{
    return QString::fromLatin1(NavigationAction::ExtensionPrefix) + extensionId;
}

QString navigationExtensionIdFromAction(const QString &actionId)
{
    const QString prefix = QString::fromLatin1(NavigationAction::ExtensionPrefix);
    return actionId.startsWith(prefix) ? actionId.mid(prefix.size()) : QString();
}

KeyBindingOverrides keyBindingOverridesFromJson(const QString &json, const KeyBindingScope &scope)
{
    KeyBindingOverrides overrides;
    const QJsonDocument document = QJsonDocument::fromJson(json.toUtf8());
    if (!document.isObject()) {
        return overrides;
    }
    const QJsonObject object = document.object();
    const bool isNav = (scope.id == QString::fromLatin1(KeyBindingScopeId::Navigation));

    const auto parseActionKeys = [&](const QString &actionId, const QJsonValue &value) {
        if (!value.isArray()) {
            return;
        }
        QList<QKeySequence> keys;
        for (const QJsonValue &entry : value.toArray()) {
            // fromString accepts nearly any text, so a stored key must read back
            // exactly as written.
            const QString text = entry.toString();
            const QKeySequence parsed = QKeySequence::fromString(text, QKeySequence::PortableText);
            if (parsed.count() < 1 || parsed.count() > 2 || parsed[0].key() == Qt::Key_unknown
                || (parsed.count() == 2 && parsed[1].key() == Qt::Key_unknown)
                || parsed.toString(QKeySequence::PortableText).compare(text, Qt::CaseInsensitive) != 0) {
                continue;
            }
            bool reserved = false;
            for (int stroke = 0; stroke < parsed.count(); ++stroke) {
                reserved = reserved || !reservedWindowKeyUse(QKeySequence(parsed[stroke]), isNav).isEmpty();
            }
            const QKeySequence key = normalizedKey(parsed);
            if (!reserved && !keys.contains(key)) {
                keys.push_back(key);
            }
        }
        overrides.insert(actionId, keys);
    };

    QSet<QString> knownActions;
    for (const KeyActionInfo &action : scope.actions) {
        knownActions.insert(action.id);
        parseActionKeys(action.id, object.value(action.id));
    }
    if (isNav) {
        for (auto it = object.constBegin(); it != object.constEnd(); ++it) {
            if (!knownActions.contains(it.key()) && !navigationExtensionIdFromAction(it.key()).isEmpty()) {
                parseActionKeys(it.key(), it.value());
            }
        }
    }
    return overrides;
}

QKeySequence normalizedKey(const QKeySequence &key)
{
    if (key.count() != 1) {
        return key;
    }
    const QKeyCombination combination = key[0];
    Qt::KeyboardModifiers modifiers = combination.keyboardModifiers();
    if ((modifiers & Qt::ShiftModifier) && isShiftedSymbol(combination.key())) {
        modifiers &= ~Qt::ShiftModifier;
    }
    return QKeySequence(QKeyCombination(modifiers, combination.key()));
}

QKeySequence keySequenceForEvent(const QKeyEvent *event)
{
    const Qt::KeyboardModifiers modifiers = event->modifiers()
        & (Qt::ShiftModifier | Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier);
    return normalizedKey(QKeySequence(QKeyCombination(modifiers, static_cast<Qt::Key>(event->key()))));
}

QString keyBindingAction(const KeyBindingMap &bindings, const QKeyEvent *event)
{
    return bindings.value(keySequenceForEvent(event));
}

QString reservedWindowKeyUse(const QKeySequence &key, bool forNavigationScope)
{
    const QKeySequence norm = normalizedKey(key);
    if (forNavigationScope) {
        if (norm == normalizedKey(QKeySequence(QStringLiteral("O")))) return QStringLiteral("Find the playing track");
        if (norm == normalizedKey(QKeySequence(QStringLiteral("R")))) return QStringLiteral("Cycle repeat");
        if (norm == normalizedKey(QKeySequence(QStringLiteral("S")))) return QStringLiteral("Cycle shuffle");
        return {};
    }
    for (const auto &[text, use] : windowKeyBindingReference()) {
        if (norm == normalizedKey(QKeySequence(text))) {
            return use;
        }
    }
    return {};
}

KeyBindingReferenceList windowKeyBindingReference()
{
    return {
        {QStringLiteral("1"), QStringLiteral("Queue; again reveals the playing track")},
        {QStringLiteral("2"), QStringLiteral("Library panels; again switches to the music explorer")},
        {QStringLiteral("3"), QStringLiteral("Playlists")},
        {QStringLiteral("4"), QStringLiteral("Search; again refreshes the index")},
        {QStringLiteral("5"), QStringLiteral("Library or free-roam file explorer")},
        {QStringLiteral("O"), QStringLiteral("Find the playing track")},
        {QStringLiteral("R"), QStringLiteral("Cycle repeat")},
        {QStringLiteral("S"), QStringLiteral("Cycle shuffle")},
    };
}

QString keyText(const QKeySequence &key)
{
    return key.toString(QKeySequence::NativeText);
}
