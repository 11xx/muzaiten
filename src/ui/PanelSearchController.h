#pragma once

#include "search/SearchMatcher.h"
#include "ui/KeybindCatalog.h"
#include "ui/MainPanelKeybindings.h"

#include <QHash>
#include <QWidget>

#include <functional>

class QLabel;
class QLineEdit;
class QKeyEvent;

struct MainPanelTarget {
    MainPanelId id = MainPanelId::Artists;
    QString label;
    QWidget *focusWidget = nullptr;

    std::function<int()> rowCount;
    std::function<int()> currentRow;
    std::function<void(int row)> setCurrentRow;
    std::function<void(int row, int scrollDirection)> setCurrentRowWithDirection;
    std::function<void()> activateCurrent;
    std::function<void()> playCurrentNow;
    std::function<void()> addCurrentToQueue;
    std::function<void()> playNextCurrent;
    std::function<void()> markCurrent;
    std::function<void()> markAll;
    std::function<void()> unmarkCurrent;
    std::function<void()> unmarkAll;
    // Called when this panel becomes active. The argument is true only when the
    // switch came from explicit keyboard panel navigation (h/l/q), so a panel can
    // open its underlying selection (e.g. the highlighted artist) on l but stay
    // put on a passive FocusIn from a mouse click.
    std::function<void(bool explicitNavigation)> prepareForFocus;
    std::function<void(int horizontal, int vertical)> moveCurrentInGrid;
    std::function<void()> clearNarrowing;
    std::function<QVector<Search::MatchDocument>()> documents;
    std::function<void()> addCurrentToPlaylist = {};  // optional; null = not supported by this panel
    // Optional; when set, returns whether the album narrowing should survive a
    // FocusPrevious (h) back to the grid instead of being cleared. Only the grid
    // target supplies it.
    std::function<bool()> narrowingPersistsOnReturn = {};
    // Optional; moves the current item one place up (delta < 0) or down in an
    // orderable panel. Only the queue target supplies it.
    std::function<void(int delta)> moveCurrentItem = {};
};

class PanelSearchController final : public QWidget {
    Q_OBJECT

public:
    explicit PanelSearchController(QWidget *parent = nullptr);

    void registerTarget(MainPanelTarget target);
    void replaceTarget(MainPanelTarget target);
    void setKeyBindingProfileName(const QString &name);
    void setKeyBindingOverrides(const KeyBindingOverrides &overrides);
    QString keyBindingProfileName() const { return m_keyBindingProfileName; }
    void setFocusOrder(const QVector<MainPanelId> &order);
    QVector<MainPanelId> focusOrder() const { return m_focusOrder; }
    void activateForMainView();
    void deactivateForNonMainView();
    void refreshPanel(MainPanelId id);
    void refreshActivePanel();
    MainPanelId activePanel() const { return m_activePanel; }
    void setActivePanel(MainPanelId id, bool focus = true);
    void setActivePanelFromString(const QString &value);

signals:
    void statusMessage(QString message, int timeoutMs);
    void activePanelChanged(MainPanelId id);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    struct PanelState {
        QString query;
        QVector<Search::PanelMatch> matches;
        int currentMatch = -1;
        QVector<Search::MatchDocument> documents;
        quint64 modelRevision = 0;
        quint64 queryRevision = 0;
        bool documentsReady = false;
        bool searching = false;
    };

    QWidget *eventWidgetFor(QObject *watched) const;
    void installTargetMappings(const MainPanelTarget &target);
    void removeTargetMappings(const MainPanelTarget &target);
    MainPanelTarget *targetForId(MainPanelId id);
    const MainPanelTarget *targetForId(MainPanelId id) const;
    MainPanelTarget *targetForWidget(QWidget *widget);
    void updatePanelActiveProperties();
    void focusActivePanel();
    void openSearch();
    void escapeSearch();
    void confirmSearch();
    void setQueryForActivePanel(const QString &query);
    void rebuildMatches(MainPanelId id, bool jumpToFirst, bool showNoMatchNotice);
    void updateSearchUi();
    void moveCurrent(int delta);
    void movePage(int direction);
    void focusRelative(int direction);
    void focusQueue();
    void focusTracks();
    void activateCurrent();
    void playCurrentNow();
    void addCurrentToQueue();
    void addCurrentToPlaylist();
    void playNextCurrent();
    void markCurrent();
    void markAll();
    void unmarkCurrent();
    void unmarkAll();
    void cycleMatch(int direction);
    bool handleAlbumGridKey(QKeyEvent *event, const QString &action, bool userKey);
    bool handlePanelKey(QKeyEvent *event, MainPanelId panel);
    bool handleSearchKey(QKeyEvent *event);
    int pageStepForActivePanel() const;
    void applyKeyBindings();

    QVector<MainPanelTarget> m_targets;
    QHash<QWidget *, MainPanelId> m_widgetToPanel;
    QHash<MainPanelId, PanelState> m_state;
    QVector<MainPanelId> m_focusOrder;
    KeyBindingMap m_keyBindings;
    QString m_keyBindingProfileName;
    KeyBindingOverrides m_keyBindingOverrides;
    QSet<QKeySequence> m_userKeys;
    QSet<QKeySequence> m_removedKeys;
    MainPanelId m_activePanel = MainPanelId::Artists;
    bool m_hasActivePanel = false;
    bool m_mainViewActive = false;
    bool m_fuzzyMode = false;

    QLabel *m_prompt = nullptr;
    QLineEdit *m_edit = nullptr;
    QLabel *m_status = nullptr;
};
