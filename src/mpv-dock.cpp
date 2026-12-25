#include "mpv-dock.hpp"
#include "playlist-table-widget.hpp"
#include "mpv-sub-dialog.hpp"
#include <QAbstractItemView>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QEvent>
#include <QFormLayout>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QScrollArea>
#include <QHeaderView>
#include <QLabel>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QFileInfo>
#include <QStyle>
#include <QStyleOptionSlider>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWheelEvent>
#include <algorithm>
#include <obs-module.h>
#include <obs-frontend-api.h>

#include "plugin-support.h"

namespace {

constexpr double DEFAULT_FADE_SECONDS = 1.0;

// QSlider only moves by a page when its groove is clicked. This one jumps to
// the clicked position and continues as a normal drag from there.
class SeekSlider : public QSlider {
public:
	explicit SeekSlider(QWidget *parent) : QSlider(Qt::Horizontal, parent) {}

protected:
	void mousePressEvent(QMouseEvent *event) override
	{
		if (event->button() == Qt::LeftButton) {
			QStyleOptionSlider option;
			initStyleOption(&option);
			const QRect groove =
				style()->subControlRect(QStyle::CC_Slider, &option, QStyle::SC_SliderGroove, this);
			const QRect handle =
				style()->subControlRect(QStyle::CC_Slider, &option, QStyle::SC_SliderHandle, this);
			if (!handle.contains(event->pos())) {
				setValue(QStyle::sliderValueFromPosition(
					minimum(), maximum(), event->pos().x() - groove.x() - handle.width() / 2,
					groove.width() - handle.width(), option.upsideDown));
			}
		}
		QSlider::mousePressEvent(event);
	}
	void wheelEvent(QWheelEvent *event) override { event->ignore(); } // Scrolls the dock, not the video
};

// File names have no spaces to wrap at, so a plain label would force the dock to be wide
class ElidedLabel : public QLabel {
public:
	explicit ElidedLabel(QWidget *parent) : QLabel(parent)
	{
		setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
	}
	QSize minimumSizeHint() const override { return QSize(40, QLabel::minimumSizeHint().height()); }

protected:
	void paintEvent(QPaintEvent *) override
	{
		QPainter painter(this);
		painter.drawText(rect(), Qt::AlignLeft | Qt::AlignVCenter,
				 fontMetrics().elidedText(text(), Qt::ElideMiddle, width()));
	}
};

QString typeName(ObsMpvSource::ItemType type)
{
	switch (type) {
	case ObsMpvSource::ItemType::Still:
		return "Still";
	case ObsMpvSource::ItemType::Film:
		return "Film";
	case ObsMpvSource::ItemType::Scene:
		return "OBS scene";
	default:
		return "Clip";
	}
}

QString endActionName(const ObsMpvSource::PlaylistItem &item)
{
	switch (item.shown_end_action()) {
	case ObsMpvSource::EndAction::Hold:
		return "Waits";
	case ObsMpvSource::EndAction::Loop:
		return "Loops";
	default:
		break;
	}
	if (item.is_image || item.is_scene())
		return QString("Next after %1 s").arg(item.still_seconds, 0, 'g', 4);
	return "Plays next";
}

void setLabelText(QLabel *label, const QString &text)
{
	if (label->text() != text)
		label->setText(text);
}

// Setting a style sheet is expensive, so only do it when something changed
void setCardStyle(QWidget *widget, const QString &style)
{
	if (widget->styleSheet() != style)
		widget->setStyleSheet(style);
}

QFont scaledFont(const QWidget *widget, double factor, bool bold)
{
	QFont font = widget->font();
	if (font.pointSizeF() > 0)
		font.setPointSizeF(font.pointSizeF() * factor);
	else
		font.setPixelSize((int)(font.pixelSize() * factor));
	font.setBold(bold);
	return font;
}

} // namespace

MpvControlDock::MpvControlDock(QWidget *parent) : QWidget(parent)
{
	setObjectName("MPVControls");
	setWindowTitle("MPV Controls and Playlist");
	setAttribute(Qt::WA_DeleteOnClose, false); // Prevent destruction on close

	m_subDialog = new MpvSubSettingsDialog(this);

	// The controls need more height than a docked panel usually gets. Without
	// scrolling the dock would force the OBS window to grow beyond the screen.
	QVBoxLayout *outerLayout = new QVBoxLayout(this);
	outerLayout->setContentsMargins(0, 0, 0, 0);
	QScrollArea *scrollArea = new QScrollArea(this);
	scrollArea->setWidgetResizable(true);
	scrollArea->setFrameShape(QFrame::NoFrame);
	scrollArea->setMinimumSize(200, 100);
	outerLayout->addWidget(scrollArea);

	QWidget *content = new QWidget(scrollArea);
	QVBoxLayout *layout = new QVBoxLayout(content);
	layout->addWidget(createLivePart(content));

	// --- Playlist ---
	m_table = new PlaylistTableWidget(this, content);
	m_table->setColumnCount(4);
	m_table->setHorizontalHeaderLabels({"Type", "Name", "Length", "At end"});
	m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
	m_table->setSelectionMode(QAbstractItemView::SingleSelection);
	m_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
	m_table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
	m_table->setMinimumHeight(140);
	layout->addWidget(m_table, 1);

	QGridLayout *listButtons = new QGridLayout();
	m_btnCue = new QPushButton("Set as next", content);
	m_btnCue->setToolTip("Play next goes to the selected item. Double-clicking the item does the same.");
	m_btnAdd = new QPushButton("Add", content);
	m_btnAdd->setToolTip(
		"Add files, or a step that switches OBS to one of your scenes (camera, capture card, browser...)");
	m_menuAdd = new QMenu(m_btnAdd);
	m_btnAdd->setMenu(m_menuAdd);
	connect(m_menuAdd, &QMenu::aboutToShow, this, &MpvControlDock::fillAddMenu);
	m_btnRemove = new QPushButton("Remove", content);
	m_btnUp = new QPushButton("Up", content);
	m_btnUp->setToolTip("Move the selected item up");
	m_btnDown = new QPushButton("Down", content);
	m_btnDown->setToolTip("Move the selected item down");
	listButtons->addWidget(m_btnCue, 0, 0, 1, 2);
	listButtons->addWidget(m_btnAdd, 0, 2, 1, 2);
	listButtons->addWidget(m_btnUp, 1, 0);
	listButtons->addWidget(m_btnDown, 1, 1);
	listButtons->addWidget(m_btnRemove, 1, 2, 1, 2);
	for (int column = 0; column < 4; ++column)
		listButtons->setColumnStretch(column, 1);
	layout->addLayout(listButtons);
	m_labelTotalDuration = new QLabel(content);
	layout->addWidget(m_labelTotalDuration);

	// --- Setup ---
	m_btnSetup = new QToolButton(content);
	m_btnSetup->setText("Setup");
	m_btnSetup->setCheckable(true);
	m_btnSetup->setAutoRaise(true);
	m_btnSetup->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
	m_btnSetup->setArrowType(Qt::RightArrow);
	layout->addWidget(m_btnSetup);
	m_setup = createSetupPart(content);
	m_setup->setVisible(false);
	layout->addWidget(m_setup);
	connect(m_btnSetup, &QToolButton::toggled, this, [this](bool open) {
		m_setup->setVisible(open);
		m_btnSetup->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
	});
	scrollArea->setWidget(content);

	// The wheel scrolls the dock and must not change values under the cursor
	const QList<QWidget *> wheelTargets = {m_comboSources, m_comboAudio, m_comboSubs,   m_spinSubDelay,
					       m_spinLoop,     m_spinFadeIn, m_spinFadeOut, m_sliderVolume,
					       m_comboType,    m_comboEnd,   m_spinStill,   m_spinVolume};
	for (QWidget *widget : wheelTargets)
		widget->installEventFilter(this);

	connect(m_btnCue, &QPushButton::clicked, this, [this] { cueRow(m_table->currentRow()); });
	connect(m_btnRemove, &QPushButton::clicked, this, &MpvControlDock::onRemoveFile);
	connect(m_btnUp, &QPushButton::clicked, this, &MpvControlDock::onMoveUp);
	connect(m_btnDown, &QPushButton::clicked, this, &MpvControlDock::onMoveDown);
	connect(m_table, &QTableWidget::itemSelectionChanged, this, [this] {
		updateItemControls();
		updateListButtons();
	});

	m_timer = new QTimer(this);
	connect(m_timer, &QTimer::timeout, this, &MpvControlDock::onTimerTick);
	m_timer->start(200);

	obs_frontend_add_event_callback(onFrontendEvent, this);
	updateSourceList();
}

// What the operator needs during the show
QWidget *MpvControlDock::createLivePart(QWidget *content)
{
	QWidget *live = new QWidget(content);
	QVBoxLayout *layout = new QVBoxLayout(live);
	layout->setContentsMargins(0, 0, 0, 0);

	QHBoxLayout *top = new QHBoxLayout();
	m_comboSources = new QComboBox(live);
	m_comboSources->setToolTip("The MPV source that this panel controls");
	m_btnLock = new QPushButton("Lock editing", live);
	m_btnLock->setCheckable(true);
	m_btnLock->setToolTip("Protects the playlist, setup, seeking and Stop during the show");
	top->addWidget(m_comboSources, 1);
	top->addWidget(m_btnLock);
	layout->addLayout(top);

	m_cards = new QBoxLayout(QBoxLayout::TopToBottom);
	auto createCard = [live](const char *name) {
		QFrame *card = new QFrame(live);
		card->setObjectName(name);
		new QVBoxLayout(card);
		return card;
	};
	m_cardNow = createCard("mpvCardNow");
	m_lblNowTitle = new QLabel(m_cardNow);
	m_lblNowName = new ElidedLabel(m_cardNow);
	m_lblNowName->setFont(scaledFont(this, 1.25, true));
	m_lblCountdown = new QLabel(m_cardNow);
	m_lblCountdown->setFont(scaledFont(this, 2.4, true));
	m_sliderSeek = new SeekSlider(m_cardNow);
	m_sliderSeek->setRange(0, 1000);
	m_lblTimeCurrent = new QLabel(m_cardNow);
	for (QWidget *widget : std::initializer_list<QWidget *>{m_lblNowTitle, m_lblNowName, m_lblCountdown,
								m_sliderSeek, m_lblTimeCurrent})
		m_cardNow->layout()->addWidget(widget);

	m_cardNext = createCard("mpvCardNext");
	m_lblNextTitle = new QLabel(m_cardNext);
	m_lblNextName = new ElidedLabel(m_cardNext);
	m_lblNextName->setFont(scaledFont(this, 1.25, true));
	m_lblNextInfo = new QLabel(m_cardNext);
	m_lblNextInfo->setWordWrap(true);
	m_lblNextHow = new QLabel(m_cardNext);
	m_lblNextHow->setWordWrap(true);
	for (QWidget *widget :
	     std::initializer_list<QWidget *>{m_lblNextTitle, m_lblNextName, m_lblNextInfo, m_lblNextHow})
		m_cardNext->layout()->addWidget(widget);
	static_cast<QVBoxLayout *>(m_cardNext->layout())->addStretch();
	m_cards->addWidget(m_cardNow, 1);
	m_cards->addWidget(m_cardNext, 1);
	layout->addLayout(m_cards);

	m_lblWarning = new QLabel(live);
	m_lblWarning->setWordWrap(true);
	m_lblWarning->setStyleSheet("color: #e0a030; font-weight: bold;");
	m_lblWarning->setVisible(false);
	layout->addWidget(m_lblWarning);

	m_btnGo = new QPushButton("Play next", live);
	m_btnGo->setFont(scaledFont(this, 1.4, true));
	m_btnGo->setMinimumHeight(56);
	m_btnGo->setToolTip("Puts the next item on the screen");
	layout->addWidget(m_btnGo);

	QGridLayout *buttons = new QGridLayout();
	m_btnPause = new QPushButton("Pause", live);
	m_btnPause->setMinimumHeight(40);
	m_btnEmergency = new QPushButton("Emergency still", live);
	m_btnEmergency->setCheckable(true);
	m_btnEmergency->setMinimumHeight(40);
	m_btnEmergency->setToolTip(
		"Pauses and covers the picture with the still chosen in Setup, or with black. Press again to return.");
	m_btnRestart = new QPushButton("Restart item", live);
	m_btnRestart->setToolTip("Go back to the beginning of the item on the screen");
	m_btnStop = new QPushButton("Stop", live);
	m_btnStop->setToolTip("Stop playback, the source becomes empty");
	buttons->addWidget(m_btnPause, 0, 0);
	buttons->addWidget(m_btnEmergency, 0, 1);
	buttons->addWidget(m_btnRestart, 1, 0);
	buttons->addWidget(m_btnStop, 1, 1);
	buttons->setColumnStretch(0, 1);
	buttons->setColumnStretch(1, 1);
	layout->addLayout(buttons);

	QHBoxLayout *volume = new QHBoxLayout();
	m_sliderVolume = new QSlider(Qt::Horizontal, live);
	m_sliderVolume->setRange(0, 100);
	m_sliderVolume->setToolTip("Volume of the item on the screen");
	volume->addWidget(new QLabel("Volume", live));
	volume->addWidget(m_sliderVolume);
	layout->addLayout(volume);

	connect(m_comboSources, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
		&MpvControlDock::onSourceChanged);
	connect(m_btnLock, &QPushButton::toggled, this, &MpvControlDock::onLockToggled);
	connect(m_btnGo, &QPushButton::clicked, this, &MpvControlDock::onGoClicked);
	connect(m_btnPause, &QPushButton::clicked, this, &MpvControlDock::onPauseClicked);
	connect(m_btnEmergency, &QPushButton::clicked, this, [this](bool on) {
		if (const MpvSourceRef source = getCurrentMpvSource())
			source->set_emergency(on);
		updateLiveView();
	});
	connect(m_btnRestart, &QPushButton::clicked, this, &MpvControlDock::onRestartClicked);
	connect(m_btnStop, &QPushButton::clicked, this, &MpvControlDock::onStopClicked);
	connect(m_sliderVolume, &QSlider::valueChanged, this, &MpvControlDock::onVolumeChanged);
	connect(m_sliderSeek, &QSlider::sliderReleased, this, &MpvControlDock::onSeekRequested);
	connect(m_sliderSeek, &QSlider::actionTriggered, this, [this](int action) {
		// Keyboard steps; the new value is set only after this signal
		if (action != QAbstractSlider::SliderMove && !m_sliderSeek->isSliderDown())
			QTimer::singleShot(0, this, &MpvControlDock::onSeekRequested);
	});
	return live;
}

// What is prepared before the show
QWidget *MpvControlDock::createSetupPart(QWidget *content)
{
	using Type = ObsMpvSource::ItemType;
	using End = ObsMpvSource::EndAction;
	QWidget *setup = new QWidget(content);
	QVBoxLayout *layout = new QVBoxLayout(setup);
	layout->setContentsMargins(0, 0, 0, 0);

	m_groupItem = new QGroupBox("Selected item", setup);
	QFormLayout *form = new QFormLayout(m_groupItem);
	form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
	m_comboType = new QComboBox(setup);
	m_comboType->addItem("Automatic", (int)Type::Auto);
	m_comboType->addItem("Still", (int)Type::Still);
	m_comboType->addItem("Clip", (int)Type::Clip);
	m_comboType->addItem("Film", (int)Type::Film);
	m_comboType->setToolTip(
		"Automatic: images are stills, videos from 10 minutes are films. Leaving a running film has to be confirmed.");
	m_comboEnd = new QComboBox(setup);
	m_comboEnd->addItem("Automatic", (int)End::Auto);
	m_comboEnd->addItem("Play the next item", (int)End::Continue);
	m_comboEnd->addItem("Wait for the operator", (int)End::Hold);
	m_comboEnd->addItem("Loop", (int)End::Loop);
	m_comboEnd->setToolTip("Automatic: stills and OBS scenes wait, everything else plays the next item");
	m_spinStill = new QDoubleSpinBox(setup);
	m_spinStill->setRange(1, 3600);
	m_spinStill->setDecimals(0);
	m_spinStill->setSuffix(" s");
	m_spinStill->setToolTip("How long a still or an OBS scene is shown if it does not wait");
	m_spinLoop = new QSpinBox(setup);
	m_spinLoop->setRange(1, 99);
	m_spinVolume = new QSpinBox(setup);
	m_spinVolume->setRange(0, 100);
	m_spinVolume->setSuffix(" %");
	m_comboAudio = new QComboBox(setup);
	m_comboSubs = new QComboBox(setup);
	for (QComboBox *combo : {m_comboAudio, m_comboSubs})
		combo->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);

	auto createFade = [setup, form](const char *label, QCheckBox *&check, QDoubleSpinBox *&spin) {
		check = new QCheckBox(label, setup);
		spin = new QDoubleSpinBox(setup);
		spin->setRange(0, 10.0);
		spin->setSuffix(" s");
		form->addRow(check, spin);
	};
	form->addRow("Type", m_comboType);
	form->addRow("At end", m_comboEnd);
	form->addRow("Show for", m_spinStill);
	form->addRow("Plays", m_spinLoop);
	form->addRow("Volume", m_spinVolume);
	form->addRow("Audio", m_comboAudio);
	form->addRow("Subtitles", m_comboSubs);
	m_spinSubDelay = new QDoubleSpinBox(setup);
	m_spinSubDelay->setRange(-600.0, 600.0);
	m_spinSubDelay->setSingleStep(0.1);
	m_spinSubDelay->setSuffix(" s");
	m_spinSubDelay->setToolTip(
		"Only for this file. A positive value shows subtitles later, a negative one earlier.");
	form->addRow("Sub. offset", m_spinSubDelay);
	m_btnLoadSubs = new QPushButton("Load subtitles...", setup);
	form->addRow(m_btnLoadSubs);
	createFade("Fade sound in", m_checkFadeIn, m_spinFadeIn);
	createFade("Fade sound out", m_checkFadeOut, m_spinFadeOut);
	layout->addWidget(m_groupItem);

	QGroupBox *groupSource = new QGroupBox("Whole playlist", setup);
	QVBoxLayout *options = new QVBoxLayout(groupSource);
	m_btnEmergencyStill = new QPushButton(setup);
	m_checkFadePlay = new QCheckBox("Fade sound in on Play next", setup);
	m_btnRestartFade = new QPushButton("Restart item with sound fade", setup);
	m_checkPlayOnActivate = new QCheckBox("Resume when the scene is shown", setup);
	m_checkRestartOnActivate = new QCheckBox("Start from the first item when the scene is shown", setup);
	m_checkDownmix = new QCheckBox("Downmix to stereo", setup);
	m_checkAutoFPS = new QCheckBox("Match OBS FPS to the file", setup);
	m_lblFpsBlocked = new QLabel(
		"OBS refused the FPS change. Stop streaming, recording and the virtual camera, then play the file again.",
		setup);
	m_lblFpsBlocked->setWordWrap(true);
	m_lblFpsBlocked->setVisible(false);
	m_btnSubSettings = new QPushButton("Subtitle style...", setup);
	QLabel *hotkeys =
		new QLabel("Keyboard shortcuts: OBS Settings > Hotkeys, under the name of this source.", setup);
	hotkeys->setWordWrap(true);
	QLabel *version = new QLabel(QString("Version %1").arg(PLUGIN_VERSION), setup);
	for (QWidget *widget :
	     std::initializer_list<QWidget *>{m_btnEmergencyStill, m_checkFadePlay, m_btnRestartFade,
					      m_checkPlayOnActivate, m_checkRestartOnActivate, m_checkDownmix,
					      m_checkAutoFPS, m_lblFpsBlocked, m_btnSubSettings, hotkeys, version})
		options->addWidget(widget);
	layout->addWidget(groupSource);

	connect(m_comboType, QOverload<int>::of(&QComboBox::activated), this, &MpvControlDock::onTypeChanged);
	connect(m_comboEnd, QOverload<int>::of(&QComboBox::activated), this, &MpvControlDock::onEndActionChanged);
	connect(m_spinStill, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
		&MpvControlDock::onStillSecondsChanged);
	connect(m_spinVolume, QOverload<int>::of(&QSpinBox::valueChanged), this, &MpvControlDock::onItemVolumeChanged);
	connect(m_btnEmergencyStill, &QPushButton::clicked, this, &MpvControlDock::onChooseEmergencyStill);
	connect(m_btnRestartFade, &QPushButton::clicked, this, &MpvControlDock::onRestartFadeClicked);
	connect(m_checkRestartOnActivate, &QCheckBox::clicked, this,
		[this](bool checked) { setSourceFlag("restart_on_activate", checked); });
	connect(m_checkPlayOnActivate, &QCheckBox::clicked, this,
		[this](bool checked) { setSourceFlag("play_on_activate", checked); });
	connect(m_checkDownmix, &QCheckBox::clicked, this,
		[this](bool checked) { setSourceFlag("downmix_to_stereo", checked); });
	connect(m_checkAutoFPS, &QCheckBox::clicked, this,
		[this](bool checked) { setSourceFlag("auto_obs_fps", checked); });
	connect(m_btnSubSettings, &QPushButton::clicked, this, &MpvControlDock::onSubSettingsClicked);
	connect(m_btnLoadSubs, &QPushButton::clicked, this, &MpvControlDock::onLoadSubsClicked);
	connect(m_comboAudio, QOverload<int>::of(&QComboBox::activated), this, &MpvControlDock::onAudioTrackChanged);
	connect(m_comboSubs, QOverload<int>::of(&QComboBox::activated), this, &MpvControlDock::onSubTrackChanged);
	connect(m_spinSubDelay, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
		&MpvControlDock::onSubDelayChanged);
	connect(m_checkFadeIn, &QCheckBox::toggled, this, &MpvControlDock::onFadeInChanged);
	connect(m_spinFadeIn, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
		&MpvControlDock::onFadeInChanged);
	connect(m_checkFadeOut, &QCheckBox::toggled, this, &MpvControlDock::onFadeOutChanged);
	connect(m_spinFadeOut, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
		&MpvControlDock::onFadeOutChanged);
	connect(m_spinLoop, QOverload<int>::of(&QSpinBox::valueChanged), this, &MpvControlDock::onLoopCountChanged);
	return setup;
}

void MpvControlDock::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	m_cards->setDirection(width() >= 480 ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
	m_table->setColumnHidden(2, width() < 480); // Leaves room for the names; the cards show the length
}

bool MpvControlDock::eventFilter(QObject *object, QEvent *event)
{
	if (event->type() == QEvent::Wheel) {
		event->ignore(); // Passes it on to the scroll area
		return true;
	}
	return QWidget::eventFilter(object, event);
}

MpvControlDock::~MpvControlDock()
{
	obs_frontend_remove_event_callback(onFrontendEvent, this);
	m_timer->stop();
	if (m_currentWeakSource)
		obs_weak_source_release(m_currentWeakSource);
}

// --- Source selection ---

MpvSourceRef MpvControlDock::getCurrentMpvSource() const
{
	return MpvSourceRef(m_currentWeakSource ? obs_weak_source_get_source(m_currentWeakSource) : nullptr);
}

void MpvControlDock::setCurrentSource(obs_source_t *source)
{
	m_subDialog->setSource(nullptr);
	m_subDialog->hide();
	if (m_currentWeakSource)
		obs_weak_source_release(m_currentWeakSource);
	m_currentWeakSource = source ? obs_source_get_weak_source(source) : nullptr;
	m_lastRevision = 0;
	m_lastCurrentIndex = -1;
	m_lastState = OBS_MEDIA_STATE_NONE;
	{
		const QSignalBlocker blocker(m_table);
		m_table->clearSelection();
		m_table->setCurrentCell(-1, -1);
	}
	updatePlaylistTable();
}

void MpvControlDock::onFrontendEvent(enum obs_frontend_event event, void *data)
{
	auto *dock = static_cast<MpvControlDock *>(data);
	if (event == OBS_FRONTEND_EVENT_EXIT || event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CLEANUP) {
		dock->m_shuttingDown = true;
		dock->m_timer->stop();
		dock->setCurrentSource(nullptr);
	} else if (event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED ||
		   event == OBS_FRONTEND_EVENT_FINISHED_LOADING) {
		dock->m_shuttingDown = false;
		dock->m_timer->start(200);
		dock->updateSourceList();
	}
}

void MpvControlDock::onTimerTick()
{
	if (m_shuttingDown)
		return;
	if (m_ticks++ % 5 == 0 || !getCurrentMpvSource())
		updateSourceList();
	const bool available = (bool)getCurrentMpvSource();
	if (isEnabled() != available)
		setEnabled(available);
	if (!available && m_subDialog->isVisible())
		m_subDialog->hide();
	if (!isVisible())
		return; // Costs nothing while the dock is closed
	updateUiFromSource();
	updateLiveView();
}

void MpvControlDock::updateSourceList()
{
	if (m_shuttingDown)
		return;
	QStringList names;
	obs_enum_sources(
		[](void *d, obs_source_t *s) -> bool {
			if (strcmp(obs_source_get_id(s), "mpv_source") == 0)
				static_cast<QStringList *>(d)->append(QString::fromUtf8(obs_source_get_name(s)));
			return true;
		},
		&names);

	// Follow the selected source itself; its name can change and another source can take the name over
	const MpvSourceRef current = getCurrentMpvSource();
	QString wanted = current ? QString::fromUtf8(obs_source_get_name(current.source())) : QString();
	const bool keep = current && names.contains(wanted);
	if (!keep) {
		wanted = m_comboSources->currentText();
		if (!names.contains(wanted))
			wanted = names.value(0);
	}

	QStringList shown;
	for (int i = 0; i < m_comboSources->count(); ++i)
		shown.append(m_comboSources->itemText(i));
	{
		const QSignalBlocker blocker(m_comboSources);
		if (shown != names) {
			m_comboSources->clear();
			m_comboSources->addItems(names);
		}
		const int index = (int)names.indexOf(wanted);
		if (m_comboSources->currentIndex() != index)
			m_comboSources->setCurrentIndex(index);
	}

	if (!keep) {
		if (!names.isEmpty())
			onSourceChanged(m_comboSources->currentIndex());
		else if (m_currentWeakSource)
			setCurrentSource(nullptr);
	}
}

void MpvControlDock::onSourceChanged(int index)
{
	if (index < 0)
		return;
	const MpvSourceRef source(obs_get_source_by_name(m_comboSources->itemText(index).toUtf8().constData()));
	setCurrentSource(source.source());
}

// --- Display ---

// Setup always belongs to the selected item, never silently to the one on the screen
int MpvControlDock::targetRow(const MpvSourceRef &) const
{
	return m_table->currentRow();
}

void MpvControlDock::cueRow(int row)
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->playlist_cue(row);
	updatePlaylistTable();
	updateLiveView();
}

void MpvControlDock::selectRow(int row)
{
	if (row >= 0 && row < m_table->rowCount())
		m_table->setCurrentCell(row, 0);
}

void MpvControlDock::updateUiFromSource()
{
	const MpvSourceRef source = getCurrentMpvSource();
	if (!source)
		return;

	const enum obs_media_state state = source->get_state();
	const uint64_t revision = source->get_revision();
	if (revision != m_lastRevision || state != m_lastState) {
		m_lastRevision = revision;
		m_lastState = state;

		const int current = source->get_current_index();
		const bool moved = current != m_lastCurrentIndex;
		m_lastCurrentIndex = current;
		updatePlaylistTable();
		if (moved && current >= 0)
			m_table->scrollToItem(m_table->item(current, 0));
	}
	if (!m_setup->isVisible())
		return;

	m_lblFpsBlocked->setVisible(source->is_fps_change_blocked());
	obs_data_t *settings = obs_source_get_settings(source.source());
	// These are connected to clicked(), which setChecked() does not emit
	m_checkAutoFPS->setChecked(obs_data_get_bool(settings, "auto_obs_fps"));
	m_checkRestartOnActivate->setChecked(obs_data_get_bool(settings, "restart_on_activate"));
	m_checkPlayOnActivate->setChecked(obs_data_get_bool(settings, "play_on_activate"));
	m_checkDownmix->setChecked(obs_data_get_bool(settings, "downmix_to_stereo"));
	const QString still = QString::fromUtf8(obs_data_get_string(settings, "emergency_image"));
	const QString text =
		"Emergency still: " + (still.isEmpty() ? QString("black") : QFileInfo(still).fileName().left(30));
	if (m_btnEmergencyStill->text() != text)
		m_btnEmergencyStill->setText(text);
	obs_data_release(settings);
}

void MpvControlDock::updateItemControls()
{
	const MpvSourceRef source = getCurrentMpvSource();
	ObsMpvSource::PlaylistItem item;
	const bool valid = source && source->playlist_get_item(targetRow(source), item);
	const bool file = valid && !item.is_scene(), av = file && !item.is_image;
	const bool loops = item.loop_count < 0;

	m_groupItem->setTitle(valid ? "Selected: " + m_groupItem->fontMetrics().elidedText(
							     QString::fromStdString(item.name), Qt::ElideMiddle, 180)
				    : QString("Select an item in the playlist"));
	m_comboEnd->setEnabled(valid);
	m_comboType->setEnabled(file);
	m_spinStill->setEnabled(valid && !av && item.shown_end_action() == ObsMpvSource::EndAction::Continue);
	m_spinLoop->setEnabled(av && !loops);
	for (QWidget *widget : std::initializer_list<QWidget *>{m_spinVolume, m_comboAudio, m_comboSubs, m_checkFadeIn,
								m_checkFadeOut, m_btnLoadSubs})
		widget->setEnabled(av);
	m_spinSubDelay->setEnabled(av && item.sub_track != ObsMpvSource::SUB_TRACK_NONE);
	m_spinFadeIn->setEnabled(av && item.fade_in_enabled);
	m_spinFadeOut->setEnabled(av && item.fade_out_enabled);

	const QSignalBlocker b1(m_spinVolume), b2(m_spinLoop), b3(m_checkFadeIn), b4(m_spinFadeIn), b5(m_checkFadeOut),
		b6(m_spinFadeOut), b7(m_comboAudio), b8(m_comboSubs), b9(m_spinStill), b10(m_spinSubDelay);
	m_spinSubDelay->setValue(item.sub_delay);
	if (!m_comboType->view()->isVisible())
		m_comboType->setCurrentIndex(std::max(m_comboType->findData((int)item.type), 0));
	if (!m_comboEnd->view()->isVisible())
		m_comboEnd->setCurrentIndex(
			m_comboEnd->findData((int)(loops ? ObsMpvSource::EndAction::Loop : item.end_action)));
	m_spinStill->setValue(item.still_seconds);
	m_spinVolume->setValue((int)(item.volume + 0.5));
	m_spinLoop->setValue(std::max(item.loop_count, 1));
	m_checkFadeIn->setChecked(item.fade_in_enabled);
	m_spinFadeIn->setValue(item.fade_in);
	m_checkFadeOut->setChecked(item.fade_out_enabled);
	m_spinFadeOut->setValue(item.fade_out);

	auto populate = [](QComboBox *combo, const std::vector<ObsMpvSource::MpvTrack> &tracks, int selected,
			   const QString &external, bool allowNone) {
		if (combo->view()->isVisible())
			return; // Do not pull the list from under the user
		combo->clear();
		if (allowNone)
			combo->addItem("None", ObsMpvSource::SUB_TRACK_NONE);
		for (const auto &track : tracks)
			combo->addItem(QString::fromStdString(track.name), track.id);
		if (!external.isEmpty())
			combo->addItem("External: " + external, ObsMpvSource::SUB_TRACK_EXTERNAL);
		combo->setCurrentIndex(std::max(combo->findData(selected), 0));
	};
	populate(m_comboAudio, item.audio_tracks, item.audio_track, QString(), false);
	populate(m_comboSubs, item.sub_tracks, item.sub_track,
		 QString::fromStdString(item.ext_sub_path).section('/', -1), true);
}

void MpvControlDock::updatePlaylistTable()
{
	const MpvSourceRef source = getCurrentMpvSource();
	const std::vector<ObsMpvSource::PlaylistItem> items = source ? source->playlist_snapshot()
								     : std::vector<ObsMpvSource::PlaylistItem>();
	const int current = source ? source->get_current_index() : -1;
	const int next = source ? source->get_next_index() : -1;
	const bool stopped = !source || source->is_idle();

	double total = 0.0;
	{
		const QSignalBlocker blocker(m_table);
		m_table->setRowCount((int)items.size());
		for (int row = 0; row < (int)items.size(); ++row) {
			const auto &item = items[(size_t)row];
			const bool isCurrent = row == current && !stopped;
			total += item.duration;

			QString subs = item.sub_track == ObsMpvSource::SUB_TRACK_NONE ? "off" : "on";
			const QString details = item.is_scene()
							? "Scene in OBS"
							: QString("%1\n%2 %3\nSubtitles %4")
								  .arg(QString::fromStdString(item.path),
								       QString::fromStdString(item.video_info),
								       QString::fromStdString(item.audio_info), subs);
			const QString texts[] = {
				(isCurrent     ? "▶ "
				 : row == next ? "→ "
					       : "") +
					(item.is_scene() ? QString("Scene") : typeName(item.shown_type())),
				QString::fromStdString(item.name),
				item.duration > 0 ? formatTime(item.duration) : QString("–"),
				endActionName(item),
			};
			for (int column = 0; column < 4; ++column) {
				auto *cell = new QTableWidgetItem(texts[column]);
				cell->setFlags(cell->flags() & ~Qt::ItemIsEditable);
				cell->setToolTip(details);
				if (isCurrent || row == next) {
					QFont font = m_table->font();
					font.setBold(true);
					cell->setFont(font);
					cell->setBackground(isCurrent ? QColor(200, 50, 50, 70)
								      : QColor(50, 160, 80, 60));
				}
				m_table->setItem(row, column, cell);
			}
		}
	}
	m_labelTotalDuration->setText(QString("%1 items, %2").arg(items.size()).arg(formatTime(total)));
	updateItemControls();
	updateListButtons();
}

void MpvControlDock::updateListButtons()
{
	const MpvSourceRef source = getCurrentMpvSource();
	const int row = m_table->currentRow();
	const bool onScreen = source && row == source->get_current_index() && !source->is_idle();
	const bool editable = !m_locked && row >= 0;
	m_btnCue->setEnabled(row >= 0);
	m_btnAdd->setEnabled(!m_locked);
	m_btnUp->setEnabled(editable && row > 0);
	m_btnDown->setEnabled(editable && row < m_table->rowCount() - 1);
	m_btnRemove->setEnabled(editable && !onScreen);
	m_btnRemove->setToolTip(onScreen ? "The item on the screen cannot be removed"
					 : "Remove the selected item from the playlist");
}

void MpvControlDock::updateLiveView()
{
	const MpvSourceRef source = getCurrentMpvSource();
	ObsMpvSource::PlaylistItem now, next;
	const enum obs_media_state state = source ? source->get_state() : OBS_MEDIA_STATE_NONE;
	const bool idle = !source || source->is_idle();
	const bool hasNow = !idle && source->playlist_get_item(source->get_current_index(), now);
	const bool hasNext = source && source->playlist_get_item(source->get_next_index(), next);
	const bool emergency = source && source->is_emergency();
	const bool scene = source && source->is_scene_item();
	const bool ended = state == OBS_MEDIA_STATE_ENDED;
	const bool paused = state == OBS_MEDIA_STATE_PAUSED && !emergency;
	const bool visible = source && (scene || source->is_in_program());
	const double duration = source && !scene ? source->get_duration() : 0.0;
	const bool timed = hasNow && !now.is_image && !scene && duration > 0.0;
	const double remaining = source ? source->get_time_remaining() : 0.0;

	// On the screen
	const QString status = emergency ? "Emergency still"
			       : ended   ? "Finished, waiting"
			       : paused  ? "Paused"
					 : QString();
	const QString place = !hasNow && !emergency ? "Nothing is playing"
			      : visible             ? "On screen"
						    : "Not in the program";
	setLabelText(m_lblNowTitle, place + (hasNow ? " · " + typeName(now.shown_type()) : QString()) +
					    (status.isEmpty() ? QString() : " · " + status));
	setLabelText(m_lblNowName, hasNow ? QString::fromStdString(now.name) : QString("–"));
	setLabelText(m_lblCountdown,
		     timed    ? "-" + formatTime(remaining)
		     : hasNow ? (now.shown_end_action() == ObsMpvSource::EndAction::Continue ? endActionName(now)
											     : QString("Holding"))
			      : QString("–"));
	const bool endsSoon = timed && !ended && !paused && remaining <= 30.0 &&
			      now.shown_end_action() != ObsMpvSource::EndAction::Loop;
	setCardStyle(m_lblCountdown, endsSoon ? "color: #e0a030;" : "");
	const char *nowColor = !hasNow && !emergency             ? "#777777"
			       : emergency || paused || !visible ? "#e0a030"
								 : "#d04848";
	setCardStyle(m_cardNow,
		     QString("QFrame#mpvCardNow { border: 2px solid %1; border-radius: 6px; }").arg(nowColor));
	setCardStyle(m_cardNext, "QFrame#mpvCardNext { border: 2px solid #3f9f5f; border-radius: 6px; }");

	if (m_sliderSeek->isSliderDown()) {
		setLabelText(m_lblTimeCurrent, formatTime(duration * m_sliderSeek->value() / 1000.0));
	} else {
		const double position = source && timed ? source->get_time_pos() : 0.0;
		m_sliderSeek->setValue(timed ? (int)(position / duration * 1000.0) : 0);
		setLabelText(m_lblTimeCurrent,
			     timed ? formatTime(position) + " of " + formatTime(duration) : QString(" "));
	}
	m_sliderSeek->setEnabled(timed && !m_locked);
	m_sliderSeek->setToolTip(m_locked ? "Locked" : "Seek");

	// Next
	setLabelText(m_lblNextTitle, hasNext ? "Next · " + typeName(next.shown_type()) : QString("Next"));
	setLabelText(m_lblNextName, hasNext ? QString::fromStdString(next.name) : QString("End of the playlist"));
	QStringList info;
	if (hasNext) {
		if (next.duration > 0)
			info << formatTime(next.duration);
		if (next.fps > 0)
			info << QString("%1 fps").arg(next.fps, 0, 'f', 2);
		if (next.audio_channels > 0)
			info << (next.audio_channels == 1   ? "mono"
				 : next.audio_channels == 2 ? "stereo"
				 : next.audio_channels == 6 ? "5.1"
							    : QString("%1 ch").arg(next.audio_channels));
		if (!next.is_image && !next.is_scene())
			info << (next.sub_track == ObsMpvSource::SUB_TRACK_NONE ? QString("no subtitles")
				 : next.sub_delay == 0.0                        ? QString("subtitles on")
										: QString("subtitles %1%2 s")
								   .arg(next.sub_delay > 0 ? "+" : "")
								   .arg(next.sub_delay, 0, 'g', 5));
	}
	setLabelText(m_lblNextInfo, info.join(" · "));
	const bool automatic = hasNow && !ended && now.shown_end_action() == ObsMpvSource::EndAction::Continue;
	setLabelText(m_lblNextHow, !hasNext ? QString() : automatic ? "Starts by itself" : "Waits for Play next");

	// Warnings
	QStringList warnings;
	if (source) {
		obs_data_t *settings = obs_source_get_settings(source.source());
		if (obs_data_get_bool(settings, "restart_on_activate"))
			warnings << "Returning to this scene in OBS starts the playlist from the first item (Setup).";
		obs_data_release(settings);
		if (hasNow && !visible)
			warnings << "Another scene is in the program. Play next returns to the playlist.";
	}
	setLabelText(m_lblWarning, warnings.join("\n"));
	m_lblWarning->setVisible(!warnings.isEmpty());

	// Buttons
	const bool confirm = source && source->is_go_unconfirmed();
	const QString go = confirm ? "Press again to leave the film" : "Play next";
	if (m_btnGo->text() != go)
		m_btnGo->setText(go);
	setCardStyle(m_btnGo, confirm ? "QPushButton { background-color: #b07010; color: white; }"
				      : "QPushButton:enabled { background-color: #2f7f4a; color: white; }");
	m_btnGo->setEnabled(hasNext);
	const QString pause = paused ? "Resume" : "Pause";
	if (m_btnPause->text() != pause)
		m_btnPause->setText(pause);
	m_btnPause->setEnabled(paused || (timed && !ended && !emergency));
	m_btnEmergency->setChecked(emergency);
	const QString cover = emergency ? "Back to the program" : "Emergency still";
	if (m_btnEmergency->text() != cover)
		m_btnEmergency->setText(cover);
	setCardStyle(m_btnEmergency, emergency ? "QPushButton { background-color: #b03030; color: white; }" : "");
	m_btnRestart->setEnabled(timed && !m_locked);
	m_btnStop->setEnabled(hasNow && !m_locked);

	m_sliderVolume->setEnabled(timed);
	if (!m_sliderVolume->isSliderDown()) {
		const QSignalBlocker blocker(m_sliderVolume);
		m_sliderVolume->setValue(hasNow ? (int)(now.volume + 0.5) : 100);
	}
}

QString MpvControlDock::formatTime(double seconds)
{
	const int total = (int)seconds;
	return QString("%1:%2:%3")
		.arg(total / 3600, 2, 10, QChar('0'))
		.arg(total / 60 % 60, 2, 10, QChar('0'))
		.arg(total % 60, 2, 10, QChar('0'));
}

// --- Transport ---

void MpvControlDock::onGoClicked()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->go(m_checkFadePlay->isChecked() ? DEFAULT_FADE_SECONDS : 0.0);
	updateUiFromSource();
	updateLiveView();
}

void MpvControlDock::onPauseClicked()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->toggle_pause();
	updateLiveView();
}

void MpvControlDock::onLockToggled(bool locked)
{
	m_locked = locked;
	m_btnLock->setText(locked ? "Locked" : "Lock editing");
	m_setup->setEnabled(!locked);
	if (locked)
		m_btnSetup->setChecked(false);
	m_btnSetup->setEnabled(!locked);
	updateListButtons();
	updateLiveView();
}

void MpvControlDock::onChooseEmergencyStill()
{
	const QString file = QFileDialog::getOpenFileName(
		this, "Emergency Still", "", "Images (*.png *.jpg *.jpeg *.bmp *.tga *.webp);;All Files (*)");
	const MpvSourceRef source = getCurrentMpvSource();
	if (file.isEmpty() || !source)
		return;
	obs_data_t *settings = obs_data_create();
	obs_data_set_string(settings, "emergency_image", file.toUtf8().constData());
	obs_source_update(source.source(), settings);
	obs_data_release(settings);
}

void MpvControlDock::onStopClicked()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		obs_source_media_stop(source.source());
}

void MpvControlDock::onRestartClicked()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->seek(0);
}

void MpvControlDock::onRestartFadeClicked()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->playlist_restart_with_fade(DEFAULT_FADE_SECONDS);
}

void MpvControlDock::onSeekRequested()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->seek(m_sliderSeek->value() / 1000.0 * source->get_duration());
}

// --- Item settings ---

void MpvControlDock::setSourceFlag(const char *key, bool value)
{
	const MpvSourceRef source = getCurrentMpvSource();
	if (!source)
		return;
	obs_data_t *settings = obs_data_create();
	obs_data_set_bool(settings, key, value);
	obs_source_update(source.source(), settings);
	obs_data_release(settings);
}

void MpvControlDock::onVolumeChanged(int value)
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_volume(source->get_current_index(), value);
}

void MpvControlDock::onItemVolumeChanged(int value)
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_volume(targetRow(source), value);
}

void MpvControlDock::onSubDelayChanged(double value)
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_sub_delay(targetRow(source), value);
}

void MpvControlDock::onTypeChanged()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_type(targetRow(source), (ObsMpvSource::ItemType)m_comboType->currentData().toInt());
}

void MpvControlDock::onEndActionChanged()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_end_action(targetRow(source),
					    (ObsMpvSource::EndAction)m_comboEnd->currentData().toInt());
}

void MpvControlDock::onStillSecondsChanged(double value)
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_still_seconds(targetRow(source), value);
}

void MpvControlDock::onAudioTrackChanged()
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_audio_track(targetRow(source), m_comboAudio->currentData().toInt());
}

void MpvControlDock::onSubTrackChanged()
{
	if (const MpvSourceRef source = getCurrentMpvSource()) {
		source->item_set_sub_track(targetRow(source), m_comboSubs->currentData().toInt());
		updateItemControls();
		updatePlaylistTable();
	}
}

void MpvControlDock::onLoopCountChanged(int value)
{
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_loop_count(targetRow(source), value);
}

void MpvControlDock::onFadeInChanged()
{
	m_spinFadeIn->setEnabled(m_checkFadeIn->isChecked());
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_fade_in(targetRow(source), m_checkFadeIn->isChecked(), m_spinFadeIn->value());
}

void MpvControlDock::onFadeOutChanged()
{
	m_spinFadeOut->setEnabled(m_checkFadeOut->isChecked());
	if (const MpvSourceRef source = getCurrentMpvSource())
		source->item_set_fade_out(targetRow(source), m_checkFadeOut->isChecked(), m_spinFadeOut->value());
}

void MpvControlDock::onLoadSubsClicked()
{
	ObsMpvSource::PlaylistItem target;
	{
		const MpvSourceRef source = getCurrentMpvSource();
		if (!source || !source->playlist_get_item(targetRow(source), target))
			return;
	}

	const QString file = QFileDialog::getOpenFileName(this, "Load Subtitle File", "",
							  "Subtitles (*.srt *.ass *.vtt *.sub);;All Files (*)");
	if (file.isEmpty())
		return;

	// The playlist could change while the dialog was open
	const MpvSourceRef source = getCurrentMpvSource();
	if (!source)
		return;
	const auto items = source->playlist_snapshot();
	for (size_t i = 0; i < items.size(); ++i) {
		if (items[i].uid == target.uid && items[i].path == target.path)
			source->item_set_external_sub((int)i, file.toStdString());
	}
}

void MpvControlDock::onSubSettingsClicked()
{
	const MpvSourceRef source = getCurrentMpvSource();
	if (!source)
		return;
	m_subDialog->setSource(source.source());
	m_subDialog->show();
	m_subDialog->raise();
	m_subDialog->activateWindow();
}

// --- Playlist editing ---

void MpvControlDock::fillAddMenu()
{
	m_menuAdd->clear();
	m_menuAdd->addAction("Files...", this, &MpvControlDock::onAddFiles);

	QMenu *scenes = m_menuAdd->addMenu("Switch to OBS scene");
	struct obs_frontend_source_list list = {};
	obs_frontend_get_scenes(&list);
	for (size_t i = 0; i < list.sources.num; ++i) {
		const QString name = QString::fromUtf8(obs_source_get_name(list.sources.array[i]));
		const std::string uuid = obs_source_get_uuid(list.sources.array[i]);
		scenes->addAction(QString(name).replace("&", "&&"), this, [this, name, uuid] {
			if (const MpvSourceRef source = getCurrentMpvSource())
				source->playlist_add_scene(name.toStdString(), uuid);
			updatePlaylistTable();
		});
	}
	obs_frontend_source_list_free(&list);
}

void MpvControlDock::onAddFiles()
{
	// Do not hold a reference while the dialog is open, but add to the source it was opened for
	obs_weak_source_t *weak = m_currentWeakSource;
	if (!weak)
		return;
	obs_weak_source_addref(weak);
	const QStringList files = QFileDialog::getOpenFileNames(this, "Add Media Files", "", "All Files (*)");
	const MpvSourceRef source(obs_weak_source_get_source(weak));
	obs_weak_source_release(weak);
	if (!source || files.isEmpty())
		return;

	std::vector<std::string> paths;
	for (const QString &file : files)
		paths.push_back(file.toStdString());
	source->playlist_add_multiple(paths);
	updatePlaylistTable();
}

void MpvControlDock::onRemoveFile()
{
	const MpvSourceRef source = getCurrentMpvSource();
	if (!source || m_locked || m_table->currentRow() < 0)
		return;
	source->playlist_remove(m_table->currentRow());
	updatePlaylistTable();
}

void MpvControlDock::onMoveUp()
{
	const MpvSourceRef source = getCurrentMpvSource();
	const int row = m_table->currentRow();
	if (!source || row <= 0)
		return;
	source->playlist_move(row, row - 1);
	updatePlaylistTable();
	selectRow(row - 1);
}

void MpvControlDock::onMoveDown()
{
	const MpvSourceRef source = getCurrentMpvSource();
	const int row = m_table->currentRow();
	if (!source || row < 0 || row >= m_table->rowCount() - 1)
		return;
	source->playlist_move(row, row + 1);
	updatePlaylistTable();
	selectRow(row + 1);
}
