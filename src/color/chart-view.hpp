/* Camera colour calibration - frame view with draggable chart corners
 *
 * SPDX-License-Identifier: GPLv2
 *
 * Shows a captured frame scaled to fit (aspect kept, letterboxed), four
 * corner handles the operator drags onto the chart's corners, and the
 * chart's columns x rows patch grid drawn through the same homography
 * (ptzcolor::homography) that sampling uses, so what is drawn is what is
 * read. While a handle is dragged a round magnifier loupe (about 4x, near
 * the pointer but kept inside the widget and away from the finger/cursor)
 * shows the pixels under the handle with a crosshair.
 *
 * Coordinates: quads are in IMAGE pixels (same space as CapturedFrame and
 * ptzcolor::samplePatches), corners TL,TR,BR,BL. The widget converts to and
 * from widget coordinates itself.
 *
 * UI thread only. Touch friendly: handles have a 24 px (logical) hit radius,
 * keyboard: Tab cycles handles, arrow keys nudge 1 image px (Shift: 10).
 */
#pragma once

#include <QImage>
#include <QPointF>
#include <QWidget>
#include <map>
#include <string>
#include "color-math.hpp"

class ChartView : public QWidget {
	Q_OBJECT

public:
	explicit ChartView(QWidget *parent = nullptr);
	~ChartView() override;

	/* A new frame. Keeps the current quad if it still fits inside the image,
	 * otherwise resets to defaultQuad() */
	void setImage(const QImage &image);
	QImage image() const { return m_image; }

	/* Does not emit quadChanged */
	void setQuad(const ptzcolor::Quad &quad);
	ptzcolor::Quad quad() const { return m_quad; }
	/* A centred upright rectangle with the chart's 4:6 shape, about half
	 * the frame height */
	ptzcolor::Quad defaultQuad() const;

	/* Grid drawn inside the quad; defaults 4 x 6 (spyder24) */
	void setGrid(int columns, int rows);
	void setGridVisible(bool visible);

	/* After a read: patch centres (image px) to mark; empty clears. Marks may
	 * be coloured by quality (green fine / amber / red) via the dE map */
	void setSpots(const std::map<std::string, ptzcolor::Point> &spots,
		      const std::map<std::string, double> &de_after = {});
	void clearSpots();

	/* Read-only shows the frame and grid without handles (result pages,
	 * the live preview while the chart is being looked for). A read-only
	 * view takes no keyboard focus */
	void setEditable(bool editable);
	bool isEditable() const { return m_editable; }

	/* Hides the outline, grid and handles, leaving just the picture (the
	 * live preview before the chart is found). Default shown */
	void setQuadVisible(bool visible);
	bool isQuadVisible() const { return m_quadVisible; }

	QSize sizeHint() const override;
	QSize minimumSizeHint() const override;

signals:
	/* Emitted while dragging (throttled to repaint rate) and on release */
	void quadChanged(const ptzcolor::Quad &quad);
	/* Emitted once when a drag ends */
	void quadEdited(const ptzcolor::Quad &quad);

protected:
	void paintEvent(QPaintEvent *event) override;
	void mousePressEvent(QMouseEvent *event) override;
	void mouseMoveEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
	void keyPressEvent(QKeyEvent *event) override;
	void resizeEvent(QResizeEvent *event) override;
	/* Tab / Shift+Tab step through the four handles before leaving */
	bool focusNextPrevChild(bool next) override;

private:
	QPointF imageToWidget(const ptzcolor::Point &p) const;
	ptzcolor::Point widgetToImage(const QPointF &p) const;
	int handleAt(const QPointF &widget_pos) const; /* -1 none */
	double viewScale() const;                      /* widget px per image px */
	QPointF viewOffset() const;                    /* widget position of image (0,0) */
	ptzcolor::Point clampToImage(const ptzcolor::Point &p) const;
	bool quadInsideImage(const ptzcolor::Quad &q) const;
	void paintLoupe(QPainter &p, const ptzcolor::Point &centre);

	QImage m_image;
	ptzcolor::Quad m_quad{};
	int m_columns = 4;
	int m_rows = 6;
	bool m_gridVisible = true;
	bool m_editable = true;
	bool m_quadVisible = true;
	int m_dragHandle = -1;
	int m_focusHandle = 0;
	QPointF m_dragPos;
	QPointF m_dragOffset; /* handle centre minus pointer, widget px */
	std::map<std::string, ptzcolor::Point> m_spots;
	std::map<std::string, double> m_spotDe;
};
