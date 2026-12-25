#include "playlist-table-widget.hpp"
#include "mpv-dock.hpp"

#include <QDragEnterEvent>
#include <QDropEvent>
#include <QMimeData>
#include <QApplication>
#include <QDrag>

PlaylistTableWidget::PlaylistTableWidget(MpvControlDock *dock, QWidget *parent) : QTableWidget(parent), m_dock(dock)
{
	setAcceptDrops(true);
	setDragDropMode(QAbstractItemView::InternalMove);
	setDragDropOverwriteMode(false);
}

void PlaylistTableWidget::dragEnterEvent(QDragEnterEvent *event)
{
	if (!m_dock->isLocked() && (event->mimeData()->hasUrls() || event->source() == this)) {
		event->acceptProposedAction();
	}
}

void PlaylistTableWidget::dragMoveEvent(QDragMoveEvent *event)
{
	if (!m_dock->isLocked() && (event->mimeData()->hasUrls() || event->source() == this)) {
		event->acceptProposedAction();
	}
}

void PlaylistTableWidget::dropEvent(QDropEvent *event)
{
	const MpvSourceRef source = m_dock->getCurrentMpvSource();
	if (!source || m_dock->isLocked())
		return;

	if (event->mimeData()->hasUrls()) {
		std::vector<std::string> paths;
		for (const QUrl &url : event->mimeData()->urls()) {
			if (url.isLocalFile()) {
				paths.push_back(url.toLocalFile().toStdString());
			}
		}
		if (!paths.empty()) {
			source->playlist_add_multiple(paths);
			m_dock->updatePlaylistTable();
		}
		event->accept();
		return; // Prevent QTableWidget default handling
	} else if (event->source() == this) {
		int fromRow = selectionModel()->currentIndex().row();
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
		int toRow = indexAt(event->position().toPoint()).row();
#else
		int toRow = indexAt(event->pos()).row();
#endif
		if (toRow == -1)
			toRow = rowCount() - 1;

		performInternalMove(fromRow, toRow);
		event->accept();
	}
}

void PlaylistTableWidget::startDrag(Qt::DropActions /*supportedActions*/)
{
	if (m_dock->isLocked())
		return;
	QDrag *drag = new QDrag(this);
	QMimeData *mimeData = new QMimeData;
	mimeData->setText("internal-move"); // Dummy data
	drag->setMimeData(mimeData);
	drag->exec(Qt::MoveAction);
}

void PlaylistTableWidget::performInternalMove(int from, int to)
{
	const MpvSourceRef source = m_dock->getCurrentMpvSource();
	if (!source)
		return;

	if (from >= 0 && from != to) {
		source->playlist_move(from, to);
		m_dock->updatePlaylistTable();
		m_dock->selectRow(to);
	}
}

void PlaylistTableWidget::mouseDoubleClickEvent(QMouseEvent *event)
{
	const int row = indexAt(event->pos()).row();
	if (row >= 0)
		m_dock->cueRow(row); // Never plays, a double click is too easy to make by mistake
	QTableWidget::mouseDoubleClickEvent(event);
}
