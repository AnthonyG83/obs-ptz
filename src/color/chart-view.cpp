/* Camera colour calibration - frame view with draggable chart corners
 *
 * SPDX-License-Identifier: GPLv2
 *
 * See chart-view.hpp.
 */
#include "chart-view.hpp"

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <algorithm>
#include <cmath>

namespace {
constexpr double kHitRadius = 24.0;     /* logical px */
constexpr double kHandleRadius = 9.0;   /* drawn radius */
constexpr double kLoupeRadius = 64.0;   /* logical px */
constexpr double kLoupeZoom = 4.0;      /* widget px per widget px of the view */
constexpr double kLoupeDistance = 90.0; /* centre of loupe from the pointer */

QColor spotColour(double de)
{
	/* Same bands as the accuracy words: fine / so-so / poor */
	if (de < 2.0)
		return QColor(60, 200, 90);
	if (de < 4.0)
		return QColor(240, 180, 40);
	return QColor(230, 60, 50);
}
} // namespace

ChartView::ChartView(QWidget *parent) : QWidget(parent)
{
	setFocusPolicy(Qt::StrongFocus);
	setMouseTracking(true);
	setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
	setAttribute(Qt::WA_OpaquePaintEvent);
}

ChartView::~ChartView() {}

void ChartView::setImage(const QImage &image)
{
	m_image = image;
	bool empty = true;
	for (const auto &p : m_quad)
		if (p.x != 0.0 || p.y != 0.0)
			empty = false;
	if (empty || !quadInsideImage(m_quad))
		m_quad = defaultQuad();
	update();
}

void ChartView::setQuad(const ptzcolor::Quad &quad)
{
	m_quad = quad;
	update();
}

ptzcolor::Quad ChartView::defaultQuad() const
{
	ptzcolor::Quad q{};
	if (m_image.isNull())
		return q;
	double iw = m_image.width();
	double ih = m_image.height();
	double h = ih * 0.5;
	double w = h * (double)std::max(1, m_columns) / (double)std::max(1, m_rows);
	if (w > iw * 0.9) {
		w = iw * 0.9;
		h = w * (double)std::max(1, m_rows) / (double)std::max(1, m_columns);
	}
	double x0 = (iw - w) / 2.0;
	double y0 = (ih - h) / 2.0;
	q[0] = {x0, y0};
	q[1] = {x0 + w, y0};
	q[2] = {x0 + w, y0 + h};
	q[3] = {x0, y0 + h};
	return q;
}

void ChartView::setGrid(int columns, int rows)
{
	m_columns = std::max(1, columns);
	m_rows = std::max(1, rows);
	update();
}

void ChartView::setGridVisible(bool visible)
{
	m_gridVisible = visible;
	update();
}

void ChartView::setSpots(const std::map<std::string, ptzcolor::Point> &spots,
			 const std::map<std::string, double> &de_after)
{
	m_spots = spots;
	m_spotDe = de_after;
	update();
}

void ChartView::clearSpots()
{
	m_spots.clear();
	m_spotDe.clear();
	update();
}

void ChartView::setEditable(bool editable)
{
	m_editable = editable;
	if (!editable)
		m_dragHandle = -1;
	setFocusPolicy(editable ? Qt::StrongFocus : Qt::NoFocus);
	setCursor(Qt::ArrowCursor);
	update();
}

void ChartView::setQuadVisible(bool visible)
{
	if (m_quadVisible == visible)
		return;
	m_quadVisible = visible;
	if (!visible)
		m_dragHandle = -1;
	update();
}

QSize ChartView::sizeHint() const
{
	return QSize(480, 270);
}

QSize ChartView::minimumSizeHint() const
{
	return QSize(160, 90);
}

double ChartView::viewScale() const
{
	if (m_image.isNull() || m_image.width() <= 0 || m_image.height() <= 0)
		return 1.0;
	return std::min((double)width() / m_image.width(), (double)height() / m_image.height());
}

QPointF ChartView::viewOffset() const
{
	double s = viewScale();
	return QPointF((width() - m_image.width() * s) / 2.0, (height() - m_image.height() * s) / 2.0);
}

QPointF ChartView::imageToWidget(const ptzcolor::Point &p) const
{
	double s = viewScale();
	QPointF o = viewOffset();
	return QPointF(o.x() + p.x * s, o.y() + p.y * s);
}

ptzcolor::Point ChartView::widgetToImage(const QPointF &p) const
{
	double s = viewScale();
	QPointF o = viewOffset();
	if (s <= 0.0)
		return {0.0, 0.0};
	return {(p.x() - o.x()) / s, (p.y() - o.y()) / s};
}

ptzcolor::Point ChartView::clampToImage(const ptzcolor::Point &p) const
{
	if (m_image.isNull())
		return p;
	return {std::clamp(p.x, 0.0, (double)m_image.width() - 1.0),
		std::clamp(p.y, 0.0, (double)m_image.height() - 1.0)};
}

bool ChartView::quadInsideImage(const ptzcolor::Quad &q) const
{
	if (m_image.isNull())
		return false;
	for (const auto &p : q) {
		if (p.x < 0.0 || p.y < 0.0 || p.x > m_image.width() - 1.0 || p.y > m_image.height() - 1.0)
			return false;
	}
	return true;
}

int ChartView::handleAt(const QPointF &widget_pos) const
{
	if (!m_editable || !m_quadVisible || m_image.isNull())
		return -1;
	int best = -1;
	double best_d = kHitRadius;
	for (int i = 0; i < 4; i++) {
		QPointF d = imageToWidget(m_quad[(size_t)i]) - widget_pos;
		double dist = std::hypot(d.x(), d.y());
		if (dist <= best_d) {
			best_d = dist;
			best = i;
		}
	}
	return best;
}

void ChartView::paintEvent(QPaintEvent *)
{
	QPainter p(this);
	p.fillRect(rect(), QColor(20, 20, 20));
	if (m_image.isNull())
		return;

	p.setRenderHint(QPainter::SmoothPixmapTransform, true);
	double s = viewScale();
	QPointF o = viewOffset();
	QRectF target(o.x(), o.y(), m_image.width() * s, m_image.height() * s);
	p.drawImage(target, m_image);
	if (!m_quadVisible)
		return;
	p.setRenderHint(QPainter::Antialiasing, true);

	ptzcolor::Homography h = ptzcolor::homography(m_quad);
	auto at = [&](double u, double v) {
		return imageToWidget(h.map(u, v));
	};

	/* Patch grid, drawn through the same homography sampling uses. A dark
	 * line under a light one keeps it visible on any picture */
	if (m_gridVisible) {
		for (int pass = 0; pass < 2; pass++) {
			QPen pen(pass == 0 ? QColor(0, 0, 0, 160) : QColor(255, 255, 255, 200));
			pen.setWidthF(pass == 0 ? 3.0 : 1.2);
			p.setPen(pen);
			for (int c = 1; c < m_columns; c++) {
				double u = (double)c / m_columns;
				p.drawLine(at(u, 0.0), at(u, 1.0));
			}
			for (int r = 1; r < m_rows; r++) {
				double v = (double)r / m_rows;
				p.drawLine(at(0.0, v), at(1.0, v));
			}
		}
	}

	/* Outline */
	QPolygonF outline;
	for (const auto &c : m_quad)
		outline << imageToWidget(c);
	for (int pass = 0; pass < 2; pass++) {
		QPen pen(pass == 0 ? QColor(0, 0, 0, 180) : QColor(80, 220, 120));
		pen.setWidthF(pass == 0 ? 4.0 : 2.0);
		p.setPen(pen);
		p.setBrush(Qt::NoBrush);
		p.drawPolygon(outline);
	}

	/* Read spots, coloured by how well each patch is corrected */
	for (const auto &it : m_spots) {
		QPointF c = imageToWidget(it.second);
		auto de = m_spotDe.find(it.first);
		QColor col = de == m_spotDe.end() ? QColor(255, 255, 255) : spotColour(de->second);
		p.setPen(QPen(QColor(0, 0, 0, 200), 1.5));
		p.setBrush(col);
		p.drawEllipse(c, 4.0, 4.0);
	}

	/* Handles */
	if (m_editable) {
		for (int i = 0; i < 4; i++) {
			QPointF c = imageToWidget(m_quad[(size_t)i]);
			bool active = i == m_dragHandle || (hasFocus() && i == m_focusHandle);
			p.setPen(QPen(QColor(0, 0, 0, 220), 2.0));
			p.setBrush(active ? QColor(255, 210, 60, 140) : QColor(255, 255, 255, 90));
			p.drawEllipse(c, kHandleRadius + 3.0, kHandleRadius + 3.0);
			p.setPen(QPen(active ? QColor(255, 210, 60) : QColor(255, 255, 255), 2.0));
			p.setBrush(Qt::NoBrush);
			p.drawEllipse(c, kHandleRadius, kHandleRadius);
			/* Small cross in the centre for precise placement */
			p.drawLine(c + QPointF(-3, 0), c + QPointF(3, 0));
			p.drawLine(c + QPointF(0, -3), c + QPointF(0, 3));
		}
		if (m_dragHandle >= 0)
			paintLoupe(p, m_quad[(size_t)m_dragHandle]);
	}
}

void ChartView::paintLoupe(QPainter &p, const ptzcolor::Point &centre)
{
	QPointF handle = imageToWidget(centre);
	/* Put the loupe away from the pointer (up-left by default, so a finger
	 * or the cursor does not cover it), flipping to stay in the widget */
	QPointF pos = handle + QPointF(-kLoupeDistance * 0.7, -kLoupeDistance * 0.7);
	if (pos.x() - kLoupeRadius < 0)
		pos.setX(handle.x() + kLoupeDistance * 0.7);
	if (pos.y() - kLoupeRadius < 0)
		pos.setY(handle.y() + kLoupeDistance * 0.7);
	pos.setX(std::clamp(pos.x(), kLoupeRadius, std::max(kLoupeRadius, width() - kLoupeRadius)));
	pos.setY(std::clamp(pos.y(), kLoupeRadius, std::max(kLoupeRadius, height() - kLoupeRadius)));

	/* Image pixels shown: the loupe covers 2R widget px at kLoupeZoom times
	 * the view's own scale */
	double s = viewScale() * kLoupeZoom;
	if (s <= 0.0)
		return;
	double half = kLoupeRadius / s;
	QRectF src(centre.x - half, centre.y - half, 2 * half, 2 * half);
	QRectF dst(pos.x() - kLoupeRadius, pos.y() - kLoupeRadius, 2 * kLoupeRadius, 2 * kLoupeRadius);

	p.save();
	QPainterPath clip;
	clip.addEllipse(dst);
	p.setClipPath(clip);
	p.fillRect(dst, Qt::black);
	p.setRenderHint(QPainter::SmoothPixmapTransform, false);
	p.drawImage(dst, m_image, src);

	/* The quad edges near the corner, so the operator sees where it sits */
	auto toLoupe = [&](const ptzcolor::Point &ip) {
		return QPointF(pos.x() + (ip.x - centre.x) * s, pos.y() + (ip.y - centre.y) * s);
	};
	p.setPen(QPen(QColor(80, 220, 120), 1.5));
	for (int i = 0; i < 4; i++) {
		const auto &a = m_quad[(size_t)i];
		const auto &b = m_quad[(size_t)((i + 1) % 4)];
		p.drawLine(toLoupe(a), toLoupe(b));
	}
	p.setClipping(false);

	/* Crosshair */
	p.setPen(QPen(QColor(0, 0, 0, 200), 3.0));
	p.drawLine(pos + QPointF(-12, 0), pos + QPointF(-4, 0));
	p.drawLine(pos + QPointF(4, 0), pos + QPointF(12, 0));
	p.drawLine(pos + QPointF(0, -12), pos + QPointF(0, -4));
	p.drawLine(pos + QPointF(0, 4), pos + QPointF(0, 12));
	p.setPen(QPen(QColor(255, 210, 60), 1.5));
	p.drawLine(pos + QPointF(-12, 0), pos + QPointF(-4, 0));
	p.drawLine(pos + QPointF(4, 0), pos + QPointF(12, 0));
	p.drawLine(pos + QPointF(0, -12), pos + QPointF(0, -4));
	p.drawLine(pos + QPointF(0, 4), pos + QPointF(0, 12));

	p.setPen(QPen(QColor(255, 255, 255), 2.0));
	p.setBrush(Qt::NoBrush);
	p.drawEllipse(dst);
	p.restore();
}

void ChartView::mousePressEvent(QMouseEvent *event)
{
	if (event->button() != Qt::LeftButton || !m_editable) {
		QWidget::mousePressEvent(event);
		return;
	}
	QPointF pos = event->position();
	int h = handleAt(pos);
	if (h < 0) {
		QWidget::mousePressEvent(event);
		return;
	}
	m_dragHandle = h;
	m_focusHandle = h;
	m_dragPos = pos;
	m_dragOffset = imageToWidget(m_quad[(size_t)h]) - pos;
	setCursor(Qt::ClosedHandCursor);
	event->accept();
	update();
}

void ChartView::mouseMoveEvent(QMouseEvent *event)
{
	QPointF pos = event->position();
	if (m_dragHandle < 0) {
		if (m_editable)
			setCursor(handleAt(pos) >= 0 ? Qt::OpenHandCursor : Qt::ArrowCursor);
		QWidget::mouseMoveEvent(event);
		return;
	}
	m_dragPos = pos;
	m_quad[(size_t)m_dragHandle] = clampToImage(widgetToImage(pos + m_dragOffset));
	update();
	emit quadChanged(m_quad);
	event->accept();
}

void ChartView::mouseReleaseEvent(QMouseEvent *event)
{
	if (m_dragHandle < 0 || event->button() != Qt::LeftButton) {
		QWidget::mouseReleaseEvent(event);
		return;
	}
	m_dragHandle = -1;
	setCursor(handleAt(event->position()) >= 0 ? Qt::OpenHandCursor : Qt::ArrowCursor);
	update();
	emit quadChanged(m_quad);
	emit quadEdited(m_quad);
	event->accept();
}

void ChartView::keyPressEvent(QKeyEvent *event)
{
	if (!m_editable || !m_quadVisible || m_image.isNull()) {
		QWidget::keyPressEvent(event);
		return;
	}
	double step = (event->modifiers() & Qt::ShiftModifier) ? 10.0 : 1.0;
	double dx = 0.0, dy = 0.0;
	switch (event->key()) {
	case Qt::Key_Left:
		dx = -step;
		break;
	case Qt::Key_Right:
		dx = step;
		break;
	case Qt::Key_Up:
		dy = -step;
		break;
	case Qt::Key_Down:
		dy = step;
		break;
	default:
		QWidget::keyPressEvent(event);
		return;
	}
	auto &c = m_quad[(size_t)std::clamp(m_focusHandle, 0, 3)];
	c = clampToImage({c.x + dx, c.y + dy});
	update();
	emit quadChanged(m_quad);
	emit quadEdited(m_quad);
	event->accept();
}

bool ChartView::focusNextPrevChild(bool next)
{
	if (m_editable && !m_image.isNull() && hasFocus()) {
		if (next && m_focusHandle < 3) {
			m_focusHandle++;
			update();
			return true;
		}
		if (!next && m_focusHandle > 0) {
			m_focusHandle--;
			update();
			return true;
		}
	}
	return QWidget::focusNextPrevChild(next);
}

void ChartView::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	update();
}
