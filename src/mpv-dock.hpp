#pragma once

#include <QWidget>
#include <QTableWidgetItem>
#include <QTimer>
#include <obs.h>
#include <obs-frontend-api.h>
#include "obs-mpv-source.hpp"

// Keeps the OBS source, and with it the ObsMpvSource, alive while it is used
class MpvSourceRef {
public:
	MpvSourceRef() = default;
	explicit MpvSourceRef(obs_source_t *source) : m_source(source) {} // Takes ownership of the reference
	MpvSourceRef(MpvSourceRef &&other) noexcept : m_source(other.m_source) { other.m_source = nullptr; }
	MpvSourceRef(const MpvSourceRef &) = delete;
	MpvSourceRef &operator=(const MpvSourceRef &) = delete;
	MpvSourceRef &operator=(MpvSourceRef &&) = delete;
	~MpvSourceRef()
	{
		if (m_source)
			obs_source_release(m_source);
	}

	obs_source_t *source() const { return m_source; }
	ObsMpvSource *get() const
	{
		return m_source ? static_cast<ObsMpvSource *>(obs_obj_get_data(m_source)) : nullptr;
	}
	ObsMpvSource *operator->() const { return get(); }
	explicit operator bool() const { return get() != nullptr; }

private:
	obs_source_t *m_source = nullptr;
};

class QComboBox;
class QLabel;
class QPushButton;
class QSlider;
class QSpinBox;
class QDoubleSpinBox;
class QCheckBox;
class QBoxLayout;
class QFrame;
class QGroupBox;
class QMenu;
class QToolButton;
class QLineEdit;
class MpvSubSettingsDialog;
class PlaylistTableWidget;

class MpvControlDock : public QWidget {
	Q_OBJECT

public:
	explicit MpvControlDock(QWidget *parent = nullptr);
	~MpvControlDock() override;

	MpvSourceRef getCurrentMpvSource() const;
	void updatePlaylistTable();
	void selectRow(int row);
	void cueRow(int row);
	bool isLocked() const { return m_locked; }

private slots:
	void onTimerTick();
	void onSourceChanged(int index);

	void onGoClicked();
	void onPauseClicked();
	void onLockToggled(bool locked);
	void onChooseEmergencyStill();
	void onStopClicked();
	void onRestartClicked();
	void onRestartFadeClicked();
	void onSeekRequested();
	void onVolumeChanged(int value);

	void onLoopCountChanged(int value);
	void onItemVolumeChanged(int value);
	void onSubDelayChanged(double value);
	void onTypeChanged();
	void onEndActionChanged();
	void onStillSecondsChanged(double value);
	void onFadeInChanged();
	void onFadeOutChanged();
	void onAudioTrackChanged();
	void onSubTrackChanged();
	void onLoadSubsClicked();
	void onSubSettingsClicked();

	void onAddFiles();
	void onRemoveFile();
	void onMoveUp();
	void onMoveDown();

private:
	QComboBox *m_comboSources;
	QSlider *m_sliderSeek;
	QSlider *m_sliderVolume;

	QBoxLayout *m_cards;
	QFrame *m_cardNow;
	QLabel *m_lblNowTitle;
	QLabel *m_lblNowName;
	QLabel *m_lblCountdown;
	QLabel *m_lblTimeCurrent;
	QFrame *m_cardNext;
	QLabel *m_lblNextTitle;
	QLabel *m_lblNextName;
	QLabel *m_lblNextInfo;
	QLabel *m_lblNextHow;
	QLabel *m_lblWarning;
	QLabel *m_lblPlaylistRemaining;

	QPushButton *m_btnGo;
	QPushButton *m_btnEmergency;
	QPushButton *m_btnLock;
	QPushButton *m_btnPause;
	QPushButton *m_btnStop;
	QPushButton *m_btnRestart;
	QPushButton *m_btnRestartFade;

	QCheckBox *m_checkRestartOnActivate;
	QCheckBox *m_checkPlayOnActivate;
	QCheckBox *m_checkDownmix;
	QCheckBox *m_checkFadePlay;

	QToolButton *m_btnSetup;
	QWidget *m_setup;
	QGroupBox *m_groupItem;
	QComboBox *m_comboType;
	QComboBox *m_comboEnd;
	QDoubleSpinBox *m_spinStill;
	QSpinBox *m_spinVolume;
	QPushButton *m_btnEmergencyStill;

	QComboBox *m_comboAudio;
	QComboBox *m_comboSubs;
	QDoubleSpinBox *m_spinSubDelay;
	QSpinBox *m_spinLoop;
	QCheckBox *m_checkFadeIn;
	QDoubleSpinBox *m_spinFadeIn;
	QCheckBox *m_checkFadeOut;
	QDoubleSpinBox *m_spinFadeOut;
	QCheckBox *m_checkAutoFPS;
	QLabel *m_lblFpsBlocked;
	QPushButton *m_btnLoadSubs;
	QPushButton *m_btnSubSettings;

	PlaylistTableWidget *m_table;
	QPushButton *m_btnCue;
	QPushButton *m_btnAdd;
	QMenu *m_menuAdd;
	QPushButton *m_btnRemove;
	QPushButton *m_btnUp;
	QPushButton *m_btnDown;
	QLabel *m_labelTotalDuration;

	QTimer *m_timer;
	MpvSubSettingsDialog *m_subDialog;
	obs_weak_source_t *m_currentWeakSource = nullptr;
	bool m_shuttingDown = false;
	uint64_t m_lastRevision = 0;
	int m_lastCurrentIndex = -1;
	enum obs_media_state m_lastState = OBS_MEDIA_STATE_NONE;
	bool m_locked = false;
	int m_ticks = 0;

	void resizeEvent(QResizeEvent *event) override;
	bool eventFilter(QObject *object, QEvent *event) override;
	static void onFrontendEvent(enum obs_frontend_event event, void *data);

	void setCurrentSource(obs_source_t *source);
	void updateSourceList();
	void updateUiFromSource();
	void updateItemControls();
	void updateLiveView();
	void updateListButtons();
	void fillAddMenu();
	QWidget *createLivePart(QWidget *content);
	QWidget *createSetupPart(QWidget *content);
	void setSourceFlag(const char *key, bool value);
	int targetRow(const MpvSourceRef &source) const;

	static QString formatTime(double seconds);
};
