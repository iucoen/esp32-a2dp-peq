"""GTK response plot using the same fixed-point coefficients as the receiver."""
from math import log10

from gi.repository import Gtk

from model import preamp_db, response_samples


class ResponseGraph(Gtk.DrawingArea):
    def __init__(self):
        super().__init__()
        self.set_size_request(480, 174)
        self.get_accessible().set_name("EQ frequency response, 20 Hz to 20 kHz, −12 to +12 dB")
        self.profile = None
        self.samples = []
        self.filters = True
        self.connect("draw", self.draw_response)

    def update(self, profile, filters):
        if profile != self.profile or filters != self.filters:
            self.profile, self.filters = profile, filters
            self.samples = list(response_samples(profile, filters)) if profile is not None else []
            self.queue_draw()

    def draw_response(self, widget, cr):
        width, height = self.get_allocated_width(), self.get_allocated_height()
        style = self.get_style_context()
        color = style.get_color(Gtk.StateFlags.NORMAL)
        Gtk.render_background(style, cr, 0, 0, width, height)
        left, right, top, bottom = 36, width - 16, 23, height - 32

        def x(hz):
            return left + (right - left) * log10(hz / 20) / 3

        def y(db):
            return (top + bottom) / 2 - db * (bottom - top) / 24

        def foreground(alpha=1):
            cr.set_source_rgba(color.red, color.green, color.blue, alpha)

        def label(value, x_pos, y_pos, align=0):
            foreground(0.9)
            cr.move_to(x_pos - align * cr.text_extents(value).width, y_pos)
            cr.show_text(value)

        def line(x1, y1, x2, y2):
            cr.move_to(x1, y1)
            cr.line_to(x2, y2)
            cr.stroke()

        cr.set_font_size(10)
        cr.set_line_width(1)
        for db in range(-12, 13, 3):
            foreground(0.46 if db == 0 else 0.18)
            line(left, y(db), right, y(db))
            label(str(db), left - 8, y(db) + 4, 1)
        for hz in (20, 50, 100, 200, 500, 1000, 2000, 5000, 10000, 20000):
            foreground(0.18)
            line(x(hz), top, x(hz), bottom)
            label(f"{hz // 1000}k" if hz >= 1000 else str(hz), x(hz), bottom + 13, 0.5)
        label("Parametric EQ response (dB)", left, 14)
        label("Frequency (Hz) · 44.1 kHz design", (left + right) / 2, height - 6, 0.5)
        if not self.samples:
            label("Correct invalid parameters to show the response", (left + right) / 2, y(0) - 8, 0.5)
            return

        headroom = -preamp_db(self.profile)
        clipping = max(db for _, db in self.samples) > headroom + 0.001
        label("Headroom exceeded · lower preamp" if clipping else "Dotted line shows headroom",
              right, 14, 1)
        cr.save()
        cr.rectangle(left, top, right - left, bottom - top)
        cr.clip()
        found, accent = style.lookup_color("theme_selected_bg_color")
        if found:
            cr.set_source_rgb(accent.red, accent.green, accent.blue)
        else:
            cr.set_source_rgb(0.22, 0.56, 0.91)
        cr.set_line_width(2)
        for hz, db in self.samples:
            cr.line_to(x(hz), y(db))
        cr.stroke()
        cr.set_line_width(1)
        cr.set_dash([2, 4])
        if clipping:
            cr.set_source_rgb(0.88, 0.22, 0.19)
        else:
            foreground(0.75)
        ceiling = max(top + 1, min(bottom - 1, y(headroom)))
        line(left, ceiling, right, ceiling)
        cr.restore()
