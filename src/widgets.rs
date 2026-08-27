use crate::theme;
use iced::mouse;
use iced::widget::canvas::{self, Canvas, Frame, Geometry, Path};
use iced::widget::{container, text};
use iced::{Color, Element, Length, Point, Rectangle, Renderer, Size, Theme};

#[derive(Debug, Clone)]
pub struct VuMeter {
    pub level: f32,
    pub peak_hold: f32,
}

impl<Message> canvas::Program<Message> for VuMeter {
    type State = ();

    fn draw(
        &self,
        _state: &Self::State,
        renderer: &Renderer,
        _theme: &Theme,
        bounds: Rectangle,
        _cursor: mouse::Cursor,
    ) -> Vec<Geometry> {
        let mut frame = Frame::new(renderer, bounds.size());
        let w = bounds.width;
        let h = bounds.height;
        if w <= 2.0 || h <= 2.0 {
            return vec![frame.into_geometry()];
        }

        frame.fill_rectangle(
            Point::ORIGIN,
            Size::new(w, h),
            theme::BG_WELL,
        );

        let level = self.level.clamp(0.0, 1.0);
        let fill_w = (w - 2.0) * level;
        if fill_w > 0.5 {
            // Segmented studio LED zones: green (0..70%), amber (70..90%), red (90..100%)
            let g_end = (w - 2.0) * 0.70;
            let a_end = (w - 2.0) * 0.90;

            let g_w = fill_w.min(g_end);
            if g_w > 0.0 {
                frame.fill_rectangle(
                    Point::new(1.0, 1.0),
                    Size::new(g_w, h - 2.0),
                    theme::SIGNAL_GREEN,
                );
            }
            if fill_w > g_end {
                let a_w = (fill_w - g_end).min(a_end - g_end);
                if a_w > 0.0 {
                    frame.fill_rectangle(
                        Point::new(1.0 + g_end, 1.0),
                        Size::new(a_w, h - 2.0),
                        theme::METER_AMBER,
                    );
                }
            }
            if fill_w > a_end {
                let r_w = fill_w - a_end;
                if r_w > 0.0 {
                    frame.fill_rectangle(
                        Point::new(1.0 + a_end, 1.0),
                        Size::new(r_w, h - 2.0),
                        theme::DANGER_RED,
                    );
                }
            }
        }

        // Peak-hold tick mark
        let peak = self.peak_hold.clamp(0.0, 1.0);
        if peak > 0.02 {
            let px = 1.0 + (w - 4.0) * peak;
            let peak_color = if peak > 0.90 {
                theme::DANGER_RED
            } else if peak > 0.70 {
                theme::METER_AMBER
            } else {
                theme::TEXT_PRIMARY
            };
            frame.fill_rectangle(
                Point::new(px, 1.0),
                Size::new(2.0, h - 2.0),
                peak_color,
            );
        }

        // Subtle outer hairline border
        let border = Path::rectangle(Point::new(0.5, 0.5), Size::new(w - 1.0, h - 1.0));
        frame.stroke(
            &border,
            canvas::Stroke::default()
                .with_color(theme::BORDER_SUBTLE)
                .with_width(1.0),
        );

        vec![frame.into_geometry()]
    }
}

pub fn vu_meter<'a, Message: 'a>(
    level: f32,
    peak_hold: f32,
    width: impl Into<Length>,
    height: f32,
) -> Element<'a, Message> {
    Canvas::new(VuMeter { level, peak_hold })
        .width(width)
        .height(Length::Fixed(height))
        .into()
}

pub fn category_badge<'a, Message: 'a>(label: &'a str, tint: Color) -> Element<'a, Message> {
    container(text(label).size(10).color(tint))
        .padding([2, 6])
        .style(theme::badge_style(tint))
        .into()
}
