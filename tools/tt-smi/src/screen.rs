// SPDX-License-Identifier: Apache-2.0
//! The live view. One thread asks each card, so that a card which does not answer holds up nobody.
//!
//! Shows only ASCII and box lines. The console window of a Korean, Japanese or Chinese Windows gives characters like the
//! degree sign, arrows and dots two places, which shifts everything behind them.

use std::collections::BTreeMap;
use std::io;
use std::sync::{Arc, Mutex, MutexGuard, PoisonError};
use std::time::{Duration, Instant};

use ratatui::Frame;
use ratatui::crossterm::event::{
    self, DisableMouseCapture, EnableMouseCapture, Event, KeyCode, KeyEventKind, KeyModifiers, MouseButton, MouseEvent,
    MouseEventKind,
};
use ratatui::crossterm::execute;
use ratatui::layout::{Constraint, Layout, Rect};
use ratatui::style::{Color, Style, Stylize};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, BorderType, Clear, Paragraph, Row, Table, Tabs, Wrap};

use crate::driver::{self, Card, Chip, Reading, TRAFFIC_WORD_BYTES, Traffic};
use crate::host::{self, Host, Process};
use crate::status::{self, Channel, Check, Finding, Level, Status};

/// The firmware renews its numbers ten times a second.
const TELEMETRY_EVERY: Duration = Duration::from_millis(500);
/// The driver wants to be asked about once a second, see TRAFFIC in ttwind_ioctl.h.
const TRAFFIC_EVERY: Duration = Duration::from_secs(1);
const LOOK_FOR_CARDS_EVERY: Duration = Duration::from_secs(2);

/// The heartbeat goes up about twice a second, so by then it has stopped.
const HEART_STOPPED_AFTER: Duration = Duration::from_secs(5);

const TABS: [&str; 6] = ["1 Cards", "2 Telemetry", "3 Memory", "4 Firmware", "5 Programs", "6 Health"];
/// Below the title, see `draw`.
const TABS_LINE: u16 = 1;
const SIDEBAR_WIDTH: u16 = 36;
/// Below this width the tables need the whole window.
const ROOM_FOR_SIDEBAR: u16 = 120;

const HELP: &str = "\
1 to 6, Tab, left, right   change the page
up, down, page up/down     scroll, when there are more rows than fit
c                          show or hide the column about this PC
h                          this help
q, Esc                     quit
mouse                      click a page, scroll with the wheel, mark text with Shift

Load and memory in use are what the programs themselves tell the driver.
The tt-metal for tt-wind does so. With other programs both stay 0.

The health page has the rules of ttwind-info check, which looks at more
but wakes the card. Problems also show at the bottom of every page.

Values turn yellow at their limit. Looking does not wake a card at rest.
Wormhole cards have no load, no memory in use and no traffic here.";

/// Sorted as `driver::cards` does it.
type Views = BTreeMap<(Chip, String), Arc<Mutex<View>>>;

/// GB in a second: to the card, from the card, out of its memory, into its memory.
type Rates = [f64; 4];

#[derive(Clone, Debug)]
struct Sample {
    reading: Reading,
    status: Status,
    rates: Option<Rates>,
    programs: Vec<Process>,
    health: Vec<Finding>,
}

/// What is known about one card. After a problem the last sample is gone, because it is no longer true.
#[derive(Clone, Debug, Default)]
struct View {
    bus_id: Option<String>,
    sample: Option<Sample>,
    problem: Option<String>,
}

struct App {
    host: Host,
    driver: String,
    cards: Vec<View>,
    tab: usize,
    scroll: usize,
    sidebar: bool,
    help: bool,
}

pub fn run(sidebar: bool) -> io::Result<()> {
    let mut app =
        App { host: host::host(), driver: "not found".into(), cards: Vec::new(), tab: 0, scroll: 0, sidebar, help: false };
    let mut views = Views::new();
    let mut looked: Option<Instant> = None;
    let mut terminal = ratatui::try_init()?;
    // the keys do everything too, so a console without a mouse is no problem
    let _ = execute!(io::stdout(), EnableMouseCapture);
    let result = loop {
        if looked.is_none_or(|time| time.elapsed() >= LOOK_FOR_CARDS_EVERY) {
            looked = Some(Instant::now());
            // an error here lasts only a moment; the next look comes soon
            if let Ok(cards) = driver::cards() {
                follow(&mut views, &cards);
                if let Some(version) = cards.first().and_then(Card::driver_version) {
                    app.driver = version;
                }
            }
        }
        app.cards = views.values().map(|view| lock(view).clone()).collect();
        if let Err(error) = terminal.draw(|frame| draw(frame, &mut app)) {
            break Err(error);
        }
        match event::poll(Duration::from_millis(250)) {
            Ok(false) => {}
            Ok(true) => match event::read() {
                Ok(Event::Key(key)) if key.kind != KeyEventKind::Release => {
                    let control = key.modifiers.contains(KeyModifiers::CONTROL);
                    if app.press(key.code, control) {
                        break Ok(());
                    }
                }
                Ok(Event::Mouse(mouse)) => app.mouse(mouse),
                Ok(_) => {}
                Err(error) => break Err(error),
            },
            Err(error) => break Err(error),
        }
    };
    let _ = execute!(io::stdout(), DisableMouseCapture);
    ratatui::restore();
    result
}

fn lock(view: &Mutex<View>) -> MutexGuard<'_, View> {
    view.lock().unwrap_or_else(PoisonError::into_inner)
}

/// Starts a thread for each new card and forgets those that are gone.
fn follow(views: &mut Views, cards: &[Card]) {
    let key = |card: &Card| (card.chip, card.name());
    views.retain(|name, _| cards.iter().any(|card| key(card) == *name));
    for card in cards {
        views.entry(key(card)).or_insert_with(|| {
            let view = Arc::new(Mutex::new(View::default()));
            let (card, weak) = (card.clone(), Arc::downgrade(&view));
            std::thread::spawn(move || {
                let mut asker = Asker { card, watcher: None, traffic: None, rates: None, programs: Vec::new(), beat: None };
                loop {
                    let answer = asker.ask();
                    let bus_id = asker.watcher.as_ref().and_then(|watcher| watcher.place().ok()).map(|place| place.bus_id);
                    if answer.is_err() {
                        asker.watcher = None; // after a reset the old handle never works again
                    }
                    // nobody has the view any more: the card or the program is gone
                    let Some(view) = weak.upgrade() else { return };
                    let mut view = lock(&view);
                    view.bus_id = bus_id.or(view.bus_id.take());
                    (view.sample, view.problem) = match answer {
                        Ok(sample) => (Some(sample), None),
                        Err(error) => (None, Some(driver::explain(&error))),
                    };
                    drop(view);
                    std::thread::sleep(TELEMETRY_EVERY);
                }
            });
            view
        });
    }
}

struct Asker {
    card: Card,
    watcher: Option<driver::Watcher>,
    traffic: Option<(Instant, Traffic)>,
    rates: Option<Rates>,
    programs: Vec<Process>,
    /// The last heartbeat, and since when it is the same.
    beat: Option<(Instant, u32)>,
}

impl Asker {
    fn ask(&mut self) -> io::Result<Sample> {
        if self.watcher.is_none() {
            self.watcher = Some(self.card.watch()?);
            (self.traffic, self.rates, self.beat) = (None, None, None);
        }
        let reading = self.watcher.as_ref().expect("opened above").read()?;
        match (self.traffic, reading.traffic) {
            (Some((time, before)), Some(now)) if time.elapsed() >= TRAFFIC_EVERY => {
                self.rates = Some(rates(before, now, time.elapsed()));
                self.traffic = Some((Instant::now(), now));
            }
            (None, Some(now)) => self.traffic = Some((Instant::now(), now)),
            _ => {}
        }
        if !self.programs.iter().map(|program| program.id).eq(reading.processes.iter().copied()) {
            self.programs = reading.processes.iter().map(|id| host::process(*id)).collect();
        }
        let status = Status::of(&reading);
        let mut health = status::health(reading.link, &status);
        if let Some(now) = status.heartbeat {
            let since = self.beat.filter(|(_, before)| *before == now).map_or_else(Instant::now, |(since, _)| since);
            self.beat = Some((since, now));
            health.push(heart(since.elapsed()));
        }
        Ok(Sample { reading, status, rates: self.rates, programs: self.programs.clone(), health })
    }
}

fn heart(unchanged_for: Duration) -> Finding {
    let (level, text) = match unchanged_for >= HEART_STOPPED_AFTER {
        true => (Level::Problem, "its heartbeat stands still: the firmware hangs"),
        false => (Level::Good, "its heartbeat goes on"),
    };
    Finding { level, what: "Firmware", text: text.into() }
}

fn rates(before: Traffic, now: Traffic, time: Duration) -> Rates {
    let rate = |before: u64, now: u64| (now.saturating_sub(before) * TRAFFIC_WORD_BYTES) as f64 / 1e9 / time.as_secs_f64();
    [
        rate(before.to_card, now.to_card),
        rate(before.from_card, now.from_card),
        rate(before.from_memory, now.from_memory),
        rate(before.to_memory, now.to_memory),
    ]
}

impl App {
    /// True to quit.
    fn press(&mut self, key: KeyCode, control: bool) -> bool {
        let page = |app: &mut App, tab: usize| (app.tab, app.scroll, app.help) = (tab, 0, false);
        match key {
            KeyCode::Char('c' | 'C') if control => return true,
            KeyCode::Esc if self.help => self.help = false,
            KeyCode::Char('q' | 'Q') | KeyCode::Esc => return true,
            KeyCode::Char('h' | 'H' | '?') => self.help = !self.help,
            KeyCode::Char('c' | 'C') => self.sidebar = !self.sidebar,
            KeyCode::Char(digit @ '1'..='6') => page(self, digit as usize - '1' as usize),
            KeyCode::Tab | KeyCode::Right => page(self, (self.tab + 1) % TABS.len()),
            KeyCode::BackTab | KeyCode::Left => page(self, (self.tab + TABS.len() - 1) % TABS.len()),
            // `table` stops at the last row
            KeyCode::Down => self.scroll += 1,
            KeyCode::PageDown => self.scroll += 10,
            KeyCode::Up => self.scroll = self.scroll.saturating_sub(1),
            KeyCode::PageUp => self.scroll = self.scroll.saturating_sub(10),
            _ => {}
        }
        false
    }

    fn mouse(&mut self, mouse: MouseEvent) {
        match mouse.kind {
            MouseEventKind::Down(MouseButton::Left) if mouse.row == TABS_LINE => {
                if let Some(tab) = tab_at(mouse.column) {
                    (self.tab, self.scroll, self.help) = (tab, 0, false);
                }
            }
            MouseEventKind::ScrollDown => self.scroll += 3,
            MouseEventKind::ScrollUp => self.scroll = self.scroll.saturating_sub(3),
            _ => {}
        }
    }
}

/// The page whose name is at this column of the line with the pages.
fn tab_at(column: u16) -> Option<usize> {
    let mut next = 0;
    TABS.iter().position(|name| {
        let start = next;
        next = start + name.len() as u16 + 3; // a space on both sides, and the line to the next name
        (start..next - 1).contains(&column)
    })
}

fn draw(frame: &mut Frame, app: &mut App) {
    let problems = problems(&app.cards);
    // each can take two lines, but the page keeps most of the window; page 6 has them all
    let problem_height = (problems.len() as u16).saturating_mul(2).saturating_add(2).min((frame.area().height / 3).max(3));
    let rows = Layout::vertical([
        Constraint::Length(1),
        Constraint::Length(1),
        Constraint::Fill(1),
        Constraint::Length(if problems.is_empty() { 0 } else { problem_height }),
        Constraint::Length(1),
    ]);
    let [title, tabs, middle, problem_area, keys] = rows.areas(frame.area());

    let name = format!(" tt-smi {} for tt-wind ", env!("CARGO_PKG_VERSION"));
    frame.render_widget(Line::from(vec![name.bold().yellow(), "unofficial, not made by Tenstorrent".dark_gray()]), title);
    frame.render_widget(Tabs::new(TABS).select(app.tab).highlight_style(Style::new().bold().reversed()), tabs);
    frame.render_widget(" 1-6 page   up/down scroll   c this PC   h help   q quit".dark_gray(), keys);
    if !problems.is_empty() {
        let title = format!(" Problems: {} ", problems.len());
        let block = Block::bordered().border_type(BorderType::Rounded).title(title).yellow();
        frame.render_widget(Paragraph::new(problems).wrap(Wrap { trim: true }).block(block), problem_area);
    }

    let mut main = middle;
    if app.sidebar && middle.width >= ROOM_FOR_SIDEBAR {
        let [left, right] = Layout::horizontal([Constraint::Length(SIDEBAR_WIDTH), Constraint::Fill(1)]).areas(middle);
        this_pc(frame, left, app);
        main = right;
    }
    if app.cards.is_empty() {
        frame.render_widget(Paragraph::new("\n No card with the tt-wind driver found."), main);
    } else {
        let scroll = &mut app.scroll;
        match app.tab {
            0 => cards_page(frame, main, &app.cards, scroll),
            1 => telemetry_page(frame, main, &app.cards, scroll),
            2 => memory_page(frame, main, &app.cards, scroll),
            3 => firmware_page(frame, main, &app.cards, scroll),
            4 => programs_page(frame, main, &app.cards, scroll),
            _ => health_page(frame, main, &app.cards, scroll),
        }
    }
    if app.help {
        let size = Rect { width: 78, height: HELP.lines().count() as u16 + 2, ..Rect::default() };
        let area = frame.area();
        let (x, y) = (area.width.saturating_sub(size.width) / 2, area.height.saturating_sub(size.height) / 2);
        let popup = Rect { x, y, ..size }.intersection(area);
        frame.render_widget(Clear, popup);
        let block = Block::bordered().border_type(BorderType::Rounded).title(" Help ");
        frame.render_widget(Paragraph::new(HELP).block(block), popup);
    }
}

fn problems(cards: &[View]) -> Vec<Line<'static>> {
    let one = |(number, view): (usize, &View)| {
        let place = view.bus_id.as_ref().map(|id| format!(" ({id})")).unwrap_or_default();
        let health = view.sample.iter().flat_map(|sample| &sample.health).filter(|finding| finding.level == Level::Problem);
        let found = health.map(|finding| format!("{}: {}", finding.what, finding.text));
        let all = view.problem.iter().cloned().chain(found);
        all.map(|problem| Line::from(format!("Card {number}{place}: {problem}"))).collect::<Vec<_>>()
    };
    cards.iter().enumerate().flat_map(one).collect()
}

fn this_pc(frame: &mut Frame, area: Rect, app: &App) {
    let entries = [
        ("PC", app.host.name.clone()),
        ("Windows", app.host.windows.trim_start_matches("Windows ").to_string()),
        ("Memory", app.host.memory.clone()),
        ("Driver", app.driver.clone()),
        ("Cards", app.cards.len().to_string()),
    ];
    let lines: Vec<Line> =
        entries.into_iter().map(|(name, value)| Line::from(vec![format!("{name:<9}").yellow(), value.into()])).collect();
    let block = Block::bordered().border_type(BorderType::Rounded).title(" This PC ");
    let area = Rect { height: area.height.min(lines.len() as u16 + 2), ..area };
    frame.render_widget(Paragraph::new(lines).block(block), area);
}

type Cell = Line<'static>;

/// Draws a table, from row `scroll` on when not all rows fit.
fn table(frame: &mut Frame, area: Rect, title: &str, columns: &[(&'static str, u16)], rows: Vec<Vec<Cell>>, scroll: &mut usize) {
    let room = area.height.saturating_sub(3) as usize; // two borders and the header
    let all = rows.len();
    *scroll = (*scroll).min(all.saturating_sub(room));
    let mut block = Block::bordered().border_type(BorderType::Rounded).title(format!(" {title} "));
    if all > room && room > 0 {
        block =
            block.title_bottom(Line::from(format!(" {} to {} of {all}, up/down ", *scroll + 1, *scroll + room)).right_aligned());
    }
    let widths = columns.iter().map(|column| if column.1 == 0 { Constraint::Fill(1) } else { Constraint::Length(column.1) });
    let header = Row::new(columns.iter().map(|column| column.0)).style(Style::new().bold());
    let rows = rows.into_iter().skip(*scroll).map(Row::new);
    frame.render_widget(Table::new(rows, widths).header(header).block(block), area);
}

fn number(card: usize) -> Cell {
    Line::from(card.to_string()).bold().yellow()
}

fn good(text: impl Into<String>) -> Cell {
    Line::from(text.into()).green()
}

fn unknown() -> Cell {
    Line::from("-").dark_gray()
}

fn known(text: Option<impl ToString>) -> Cell {
    text.map_or_else(unknown, |text| good(text.to_string()))
}

/// "49.2/110": yellow once it has reached the limit. A limit of 0 is not known.
fn limited(value: Option<f64>, limit: f64, decimals: usize, limit_decimals: usize) -> Cell {
    let Some(value) = value else { return unknown() };
    let color = if limit > 0.0 && value >= limit { Color::Yellow } else { Color::Green };
    let mut spans = vec![Span::styled(format!("{value:.decimals$}"), color)];
    if limit > 0.0 {
        spans.push(format!("/{limit:.limit_decimals$}").dark_gray());
    }
    Line::from(spans)
}

/// One row for each card; a card without an answer has only its number.
fn rows(cards: &[View], columns: usize, row: impl Fn(&Sample) -> Vec<Cell>) -> Vec<Vec<Cell>> {
    let one = |(card, view): (usize, &View)| {
        let cells = view.sample.as_ref().map(&row).unwrap_or_else(|| vec![unknown(); columns - 1]);
        std::iter::once(number(card)).chain(cells).collect()
    };
    cards.iter().enumerate().map(one).collect()
}

fn cards_page(frame: &mut Frame, area: Rect, cards: &[View], scroll: &mut usize) {
    let columns = [("#", 2), ("Bus ID", 12), ("Board", 9), ("Board ID", 16), ("Memory", 10), ("Slot", 18), ("Cores", 0)];
    let rows = rows(cards, columns.len(), |sample| {
        let (status, link) = (&sample.status, sample.reading.link);
        let speed = status.memory_speed.clone().unwrap_or_default();
        let slot = format!("Gen{} x{}", link.speed, link.width);
        let slower = link.speed < link.max_speed || link.width < link.max_width;
        let best = if slower { format!(" (Gen{} x{})", link.max_speed, link.max_width) } else { String::new() };
        vec![
            good(&*sample.reading.bus_id),
            good(status.board_type.trim_start_matches("tt-")), // tt-galaxy-bh is too long
            known(status.board_id.map(|id| format!("{id:016x}"))),
            if status.memory_works { good(format!("works, {speed}")) } else { Line::from("problem").bold().red() },
            Line::from(vec![slot.green(), best.dark_gray()]),
            known(status.cores),
        ]
    });
    table(frame, area, "Cards", &columns, rows, scroll);
}

fn telemetry_page(frame: &mut Frame, area: Rect, cards: &[View], scroll: &mut usize) {
    // both tables have a row for each card and scroll together
    let height = (cards.len() as u16).saturating_add(3).min(area.height / 2);
    let [above, below, _] =
        Layout::vertical([Constraint::Length(height), Constraint::Length(height), Constraint::Fill(1)]).areas(area);

    let columns = [
        ("#", 2),
        ("Board W", 7),
        ("Core W", 7),
        ("Core temp", 9),
        ("Mem temp", 8),
        ("MHz", 9),
        ("Volt", 9),
        ("Ampere", 7),
        ("Fan rpm", 7),
        ("", 1),
    ];
    let whole = |value: Option<u32>| value.map(f64::from);
    let numbers = rows(cards, columns.len(), |sample| {
        let (status, limits) = (&sample.status, &sample.status.limits);
        vec![
            limited(whole(status.board_watts), limits.board_watts.into(), 0, 0),
            limited(whole(status.core_watts), limits.core_watts.into(), 0, 0),
            // yellow from where the firmware slows the card down
            limited(status.celsius, limits.slow_down_celsius.into(), 1, 0),
            known(status.memory_celsius),
            // the highest clock is normal for a card at work
            limited(whole(status.clock), f64::from(limits.clock) + 0.5, 0, 0),
            limited(status.volts, limits.volts_max, 2, 2),
            limited(whole(status.amperes), limits.amperes.into(), 0, 0),
            known(status.fan_rpm.filter(|rpm| *rpm > 0)),
            status.heartbeat.map_or_else(unknown, |beat| good(["|", "/", "-", "\\"][beat as usize % 4])),
        ]
    });
    table(frame, above, "Telemetry", &columns, numbers, scroll);

    let columns = [
        ("#", 2),
        ("State", 7),
        ("Load", 5),
        ("Memory in use", 14),
        ("To card", 9),
        ("From card", 9),
        ("Mem. read", 9),
        ("Mem. write", 0),
    ];
    let work = rows(cards, columns.len(), |sample| {
        let (usage, gib) = (sample.reading.usage, |bytes: u64| bytes as f64 / (1u64 << 30) as f64);
        let in_use = usage.map_or_else(|| "-".dark_gray(), |usage| format!("{:.1}", gib(usage.memory_used)).green());
        let mut cells = vec![
            if sample.reading.at_rest { Line::from("at rest").dark_gray() } else { good("awake") },
            known(usage.map(|usage| format!("{}%", (usage.busy_per_mille + 5) / 10))),
            Line::from(vec![in_use, format!("/{:.1} GB", gib(sample.status.memory_bytes)).dark_gray()]),
        ];
        cells.extend((0..4).map(|i| known(sample.rates.map(|rates| format!("{:.2}", rates[i])))));
        cells
    });
    table(frame, below, "Work (GB in a second)", &columns, work, scroll);
}

fn memory_page(frame: &mut Frame, area: Rect, cards: &[View], scroll: &mut usize) {
    let columns = [
        ("#", 2),
        ("Ch", 2),
        ("Training", 8),
        ("Test", 6),
        ("Top temp", 8),
        ("Bottom temp", 11),
        ("Fixed rd", 8),
        ("Fixed wr", 8),
        ("Lost rd", 7),
        ("Lost wr", 0),
    ];
    let check = |check| match check {
        Check::Pass => good("pass"),
        Check::Fail => Line::from("fail").bold().red(),
        Check::NotRun => unknown(),
    };
    let errors = |count: Option<u32>| match count {
        Some(count) if count > 0 => Line::from(count.to_string()).bold().yellow(),
        count => known(count),
    };
    let mut rows = Vec::new();
    for (card, view) in cards.iter().enumerate() {
        let channels: &[Channel] = view.sample.as_ref().map_or(&[], |sample| &sample.status.channels);
        if channels.is_empty() {
            rows.push(vec![number(card), unknown()]);
        }
        for (index, channel) in channels.iter().enumerate() {
            let mut row = vec![number(card), number(index)];
            if channel.enabled {
                row.extend([check(channel.training), check(channel.bist)]);
                row.extend([channel.temperature_top, channel.temperature_bottom].map(known));
                row.extend([channel.corrected_reads, channel.corrected_writes].map(errors));
                row.extend([channel.uncorrected_reads, channel.uncorrected_writes].map(errors));
            } else {
                row.push(Line::from("not used").dark_gray());
            }
            rows.push(row);
        }
    }
    table(frame, area, "Memory channels, errors fixed and lost in reads and writes", &columns, rows, scroll);
}

fn firmware_page(frame: &mut Frame, area: Rect, cards: &[View], scroll: &mut usize) {
    let columns = [
        ("#", 2),
        ("Bundle", 11),
        ("Chip manager", 13),
        ("Ethernet", 10),
        ("Board manager", 14),
        ("Memory", 7),
        ("Flash tool", 0),
    ];
    let rows = rows(cards, columns.len(), |sample| {
        let firmware = &sample.status.firmware;
        // as Tenstorrent writes it: 19.18.0, not 19.18.0.0
        let bundle = firmware.bundle.as_deref().map(|bundle| bundle.strip_suffix(".0").unwrap_or(bundle));
        vec![
            known(bundle),
            known(firmware.manager.as_ref()),
            known(firmware.ethernet.as_ref()),
            known(firmware.board.as_ref()),
            known(firmware.memory.as_ref()),
            known(firmware.flash_tool.as_ref()),
        ]
    });
    table(frame, area, "Firmware versions", &columns, rows, scroll);
}

fn programs_page(frame: &mut Frame, area: Rect, cards: &[View], scroll: &mut usize) {
    let columns = [("Card", 4), ("Process", 8), ("User", 16), ("Command", 0)];
    let mut rows = Vec::new();
    for (card, view) in cards.iter().enumerate() {
        for program in view.sample.iter().flat_map(|sample| &sample.programs) {
            rows.push(vec![number(card), good(program.id.to_string()), good(&*program.user), good(&*program.command)]);
        }
    }
    if rows.is_empty() {
        rows.push(vec![Line::default(), Line::from("none").dark_gray()]);
    }
    table(frame, area, "Programs that use a card", &columns, rows, scroll);
}

fn health_page(frame: &mut Frame, area: Rect, cards: &[View], scroll: &mut usize) {
    let columns = [("Card", 4), ("Result", 7), ("What", 14), ("", 0)];
    let mut rows = Vec::new();
    for (card, view) in cards.iter().enumerate() {
        let Some(sample) = &view.sample else {
            rows.push(vec![number(card), unknown()]);
            continue;
        };
        for finding in &sample.health {
            let result = match finding.level {
                Level::Good => good("ok"),
                Level::Note => Line::from("note").yellow(),
                Level::Problem => Line::from("PROBLEM").bold().red(),
            };
            rows.push(vec![number(card), result, finding.what.into(), finding.text.clone().into()]);
        }
    }
    table(frame, area, "Health", &columns, rows, scroll);
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::driver::Link;
    use crate::tags::*;
    use ratatui::Terminal;
    use ratatui::backend::TestBackend;

    /// A made-up card; `board` is its part number.
    fn view(board: u32, slot: u32, watts: u32) -> View {
        let telemetry = vec![
            (BOARD_ID_HIGH, board << 4),
            (BOARD_ID_LOW, slot),
            (VCORE, 725),
            (TDP, 40),
            (TDC, 51),
            (VDD_LIMITS, 0x038402BC),
            (ASIC_TEMPERATURE, 55 << 16),
            (AICLK, 1350),
            (AICLK_LIMIT_MAX, 1350),
            (DDR_STATUS, 0x5555_5555),
            (DDR_SPEED, 16000),
            (FLASH_BUNDLE_VERSION, 0x1312_0000),
            (TIMER_HEARTBEAT, 60),
            (ENABLED_GDDR, 0xFF),
            (ENABLED_TENSIX_COL, 0xFFF),
            (THERM_TRIP_COUNT, 0),
            (GDDR_0_1_TEMP, 0x3233_3435),
            (GDDR_UNCORR_ERRS, 1),
            (BOARD_POWER_LIMIT, 300),
            (INPUT_POWER, watts),
            (THM_LIMIT_THROTTLE, 90),
        ];
        let bus_id = format!("0000:{slot:02x}:00.0");
        let link = Link { speed: 4, width: 4, max_speed: 5, max_width: 16 };
        let usage = Some(driver::Use::default());
        let reading = Reading { bus_id: bus_id.clone(), link, telemetry, usage, ..Reading::default() };
        let programs = vec![Process { id: 100 + slot, user: "me".into(), command: format!("train.exe --card {slot}") }];
        let status = Status::of(&reading);
        let health = status::health(link, &status);
        let sample = Sample { status, health, reading, rates: Some([1.5, 0.0, 2.0, 3.0]), programs };
        View { bus_id: Some(bus_id), sample: Some(sample), problem: None }
    }

    fn app(cards: Vec<View>) -> App {
        let host = Host { windows: "Windows 11".into(), release: "11", name: "TEST".into(), memory: "64 GB".into() };
        App { host, driver: "1.2.3.4".into(), cards, tab: 0, scroll: 0, sidebar: true, help: false }
    }

    fn picture(app: &mut App, width: u16, height: u16) -> String {
        let mut terminal = Terminal::new(TestBackend::new(width, height)).unwrap();
        terminal.draw(|frame| draw(frame, app)).unwrap();
        let text = terminal.backend().to_string();
        let wide = text.chars().find(|c| !c.is_ascii() && !('\u{2500}'..='\u{257F}').contains(c));
        assert_eq!(wide, None, "see the top of this file");
        if std::env::var_os("SHOW").is_some() {
            println!("{text}");
        }
        text
    }

    #[test]
    fn several_cards_on_every_page() {
        let silent = View { bus_id: Some("0000:03:00.0".into()), sample: None, problem: Some("it hangs".into()) };
        let mut app = app(vec![view(0x40, 1, 157), view(0x43, 2, 94), silent, view(0x45, 4, 301)]);
        let pages: [&[&str]; 6] = [
            &["p150a", "p100a", "p300a", "0000:01:00.0", "0000:04:00.0", "Gen4 x4 (Gen5 x16)", "works, 16G", "120"],
            &["157/300", "94/300", "301/300", "55.0/90", "1350/1350", "0.72/0.90", "0.0/31.9 GB", "1.50"],
            &["pass", "52", "53"],
            &["19.18.0"],
            &["train.exe --card 1", "train.exe --card 2", "train.exe --card 4"],
            &["note", "PROBLEM", "DATA WAS WRONG", "0 times", "slows down at 90 C", "the card can do Gen5 x16"],
        ];
        for (tab, texts) in pages.iter().enumerate() {
            app.press(KeyCode::Char((b'1' + tab as u8) as char), false);
            let text = picture(&mut app, 80, 48);
            for wanted in texts.iter().chain(&["Card 2 (0000:03:00.0): it hangs"]) {
                assert!(text.contains(wanted), "page {}: {wanted}\n{text}", tab + 1);
            }
        }
    }

    #[test]
    fn a_wormhole_card_next_to_a_blackhole_one() {
        let telemetry = vec![
            (BOARD_ID_HIGH, 0x0100_0180),
            (BOARD_ID_LOW, 1),
            (ASIC_TEMPERATURE, 0x0035_8000),
            (DDR_STATUS, 0x595),
            (DDR_SPEED, 12000),
            (ETH_FW_VERSION, 0x0006_F000),
        ];
        let reading = Reading { chip: Chip::Wormhole, bus_id: "0000:05:00.0".into(), telemetry, ..Reading::default() };
        let status = Status::of(&reading);
        let health = status::health(reading.link, &status);
        let sample = Sample { reading, status, rates: None, programs: Vec::new(), health };
        let mut app = app(vec![view(0x40, 1, 157), View { sample: Some(sample), ..View::default() }]);
        let pages: [&[&str]; 6] =
            [&["n150", "problem"], &["53.5", "-/12.0 GB"], &["fail"], &["6.15.0"], &[], &["chips did not start well"]];
        for (tab, texts) in pages.iter().enumerate() {
            app.tab = tab;
            let text = picture(&mut app, 80, 40);
            for wanted in *texts {
                assert!(text.contains(wanted), "page {}: {wanted}\n{text}", tab + 1);
            }
        }
    }

    #[test]
    fn scrolls_to_the_last_card() {
        let mut app = app((1..=8).map(|slot| view(0x40, slot, 100)).collect());
        app.tab = 2;
        assert!(picture(&mut app, 100, 24).contains("of 64"));
        for _ in 0..20 {
            app.press(KeyCode::PageDown, false);
        }
        assert!(picture(&mut app, 100, 24).contains("to 64 of 64"));
        app.press(KeyCode::Up, false);
        assert!(picture(&mut app, 100, 24).contains("to 63 of 64"));
        app.press(KeyCode::Char('1'), false);
        app.press(KeyCode::PageDown, false);
        assert!(picture(&mut app, 100, 10).contains("0000:08:00.0"));
    }

    #[test]
    fn a_click_opens_the_page_under_it() {
        let mut app = app(vec![view(0x40, 1, 157)]);
        let text = picture(&mut app, 100, 24);
        let line: Vec<char> = text.lines().nth(TABS_LINE as usize).unwrap().trim_matches('"').chars().collect();
        let click = |column: usize, row| MouseEvent {
            kind: MouseEventKind::Down(MouseButton::Left),
            column: column as u16,
            row,
            modifiers: KeyModifiers::NONE,
        };
        for (tab, name) in TABS.iter().enumerate() {
            let name: Vec<char> = name.chars().collect();
            let start = line.windows(name.len()).position(|part| part == name).unwrap();
            for column in [start, start + name.len() - 1] {
                (app.tab, app.scroll) = ((tab + 1) % TABS.len(), 5);
                app.mouse(click(column, TABS_LINE));
                assert_eq!((app.tab, app.scroll), (tab, 0), "{name:?}");
            }
        }
        let tab = app.tab;
        for (column, row) in [(0, 0), (1, 2), (90, TABS_LINE), (line.iter().position(|c| *c == '\u{2502}').unwrap(), TABS_LINE)] {
            app.mouse(click(column, row));
            assert_eq!(app.tab, tab, "{column}, {row}");
        }
    }

    #[test]
    fn fits_every_window() {
        for cards in [vec![], vec![view(0x40, 1, 157)], (1..=40).map(|slot| view(0x40, slot, 9)).collect()] {
            let mut app = app(cards);
            for tab in 0..TABS.len() {
                app.tab = tab;
                for (width, height) in [(1, 1), (20, 5), (80, 24), (200, 60)] {
                    app.help = !app.help;
                    picture(&mut app, width, height);
                }
            }
            app.help = false;
            assert!(picture(&mut app, 200, 60).contains("This PC"));
            assert!(!picture(&mut app, 100, 60).contains("This PC"));
        }
    }

    #[test]
    fn a_heart_that_stops() {
        assert_eq!(heart(Duration::from_secs(1)).level, Level::Good);
        assert_eq!(heart(HEART_STOPPED_AFTER).level, Level::Problem);
    }

    #[test]
    fn traffic() {
        let now = Traffic { to_card: 1 << 24, from_card: 5, ..Traffic::default() };
        let before = Traffic { from_card: 9, ..Traffic::default() }; // a reset starts the counters again
        assert_eq!(rates(before, now, Duration::from_secs(2)), [0.536870912, 0.0, 0.0, 0.0]);
    }
}
