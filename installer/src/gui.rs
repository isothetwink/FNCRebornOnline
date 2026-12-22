//! The setup window.

use crate::config;
use crate::pipeline::{self, GameSource, Options};
use crate::platform;
use crate::report::{Event, Reporter};
use crate::tu2;
use eframe::egui::{self, Color32, RichText};
use std::collections::VecDeque;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{Receiver, channel};

pub struct SetupApp {
    /// The player's disc image or default.xex.
    source: String,
    /// Title update and DLC packages to add.
    packages: Vec<PathBuf>,
    dir: String,
    /// The Microsoft libraries are there, so their license was accepted.
    licensed: bool,
    accept: bool,
    running: bool,
    cancel: Arc<AtomicBool>,
    rx: Option<Receiver<Event>>,
    status: String,
    progress: Option<f32>,
    log: VecDeque<String>,
    result: Option<Result<String, String>>,
    show_log: bool,
    error: Option<String>,
}

impl SetupApp {
    pub fn new(dropped: Vec<PathBuf>) -> Self {
        let mut app = Self {
            source: String::new(),
            packages: Vec::new(),
            dir: String::new(),
            licensed: false,
            accept: false,
            running: false,
            cancel: Arc::new(AtomicBool::new(false)),
            rx: None,
            status: String::new(),
            progress: None,
            log: VecDeque::new(),
            result: None,
            show_log: false,
            error: None,
        };
        app.set_dir(here_install_dir().unwrap_or_else(platform::default_install_dir));
        for p in dropped {
            app.add_file(p);
        }
        app
    }

    fn dir(&self) -> PathBuf {
        PathBuf::from(self.dir.trim().trim_matches('"'))
    }

    fn set_dir(&mut self, dir: PathBuf) {
        self.dir = dir.to_string_lossy().into_owned();
        self.licensed = crate::tools::licensed(&dir);
    }

    /// A file or folder the player picked or dropped: the game, or a package.
    fn add_file(&mut self, p: PathBuf) {
        if p.is_file() && tu2::identify(&p).is_ok() {
            if !self.packages.contains(&p) {
                self.packages.push(p);
            }
        } else {
            self.source = p.to_string_lossy().into_owned();
        }
    }

    fn options(&self) -> Options {
        let src = self.source.trim().trim_matches('"');
        Options {
            dir: self.dir(),
            game: if src.is_empty() {
                GameSource::None
            } else {
                GameSource::from_path(PathBuf::from(src))
            },
            packages: self.packages.clone(),
            desktop_shortcut: true,
            integrate: true,
            accept_license: self.licensed || self.accept,
        }
    }

    pub fn resume(
        &mut self,
        ctx: &egui::Context,
        dir: PathBuf,
        game: Option<PathBuf>,
        packages: Vec<PathBuf>,
        accept: bool,
    ) {
        self.set_dir(dir);
        self.packages = packages;
        self.accept = accept;
        if let Some(p) = game {
            self.source = p.to_string_lossy().into_owned();
        }
        self.start(ctx, false);
    }

    fn start(&mut self, ctx: &egui::Context, online: bool) {
        let o = self.options();
        if !o.accept_license {
            self.error = Some("Tick the box to accept Microsoft's license terms first.".into());
            return;
        }
        if let Err(e) = pipeline::validate(&o) {
            self.error = Some(e.to_string());
            return;
        }
        self.error = None;
        self.result = None;
        self.log.clear();
        self.cancel.store(false, Ordering::Relaxed);
        let (tx, rx) = channel();
        self.rx = Some(rx);
        self.running = true;
        self.status = "Starting".into();
        let reporter = Reporter::new(Some(tx), self.cancel.clone(), false);
        let ctx = ctx.clone();
        std::thread::spawn(move || {
            let result = (|| -> anyhow::Result<String> {
                if online {
                    use crate::update::Action;
                    match crate::update::handoff(&reporter, &o)? {
                        Action::Build => {}
                        Action::Message(text) => return Ok(text),
                        Action::Restart => {
                            ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                            return Ok("Opening updated Setup".into());
                        }
                    }
                }
                reporter.check()?;
                pipeline::run_all(&reporter, &o)
            })();
            let res = result.map_err(|e| {
                let msg = format!("{e:#}");
                reporter.log(format!("ERROR: {msg}"));
                msg
            });
            reporter.close_log();
            reporter.finish(res);
            ctx.request_repaint();
        });
    }

    fn pump(&mut self) {
        let Some(rx) = &self.rx else { return };
        for e in rx.try_iter().collect::<Vec<_>>() {
            match e {
                Event::Log(l) => {
                    self.log.push_back(l);
                    while self.log.len() > 4000 {
                        self.log.pop_front();
                    }
                }
                Event::Status(s) => self.status = s,
                Event::Progress(p) => self.progress = p,
                Event::Finished(r) => {
                    self.running = false;
                    if r.is_ok() {
                        self.packages.clear();
                        self.source.clear();
                        self.set_dir(self.dir());
                    }
                    match &r {
                        Ok(s) => self.status = s.clone(),
                        Err(e) if e.contains("Cancelled") => self.status = "Cancelled.".into(),
                        Err(_) => {
                            self.status = "Setup failed.".into();
                            self.show_log = true;
                        }
                    }
                    self.result = Some(r);
                }
            }
        }
    }
}

/// When this program runs from inside an install folder, that folder.
fn here_install_dir() -> Option<PathBuf> {
    let me = std::env::current_exe().ok()?;
    let d = me.parent()?.to_path_buf();
    if pipeline::is_install_folder(&d) {
        return Some(d);
    }
    let p = d.parent()?.to_path_buf();
    pipeline::is_install_folder(&p).then_some(p)
}

impl eframe::App for SetupApp {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        self.pump();
        let ctx = ui.ctx().clone();
        if self.running {
            ctx.request_repaint_after(std::time::Duration::from_millis(100));
        }
        if !self.running {
            for f in ctx.input(|i| i.raw.dropped_files.clone()) {
                if let Some(p) = f.path {
                    self.add_file(p);
                }
            }
        }
        let dir = self.dir();
        let installed = pipeline::game_exe(&dir).exists();
        let checkout = crate::update::checkout(&dir);
        let has_game = dir.join("dist/game/default.xex").is_file();
        egui::CentralPanel::default().show_inside(ui, |ui| {
            ui.add_space(6.0);
            ui.heading(RichText::new(format!("FNC Reborn Online {}",config::APP_VERSION)).size(26.0).strong());
            ui.label(
                RichText::new(if checkout { "Git checkout. Update checks GitHub and downloads only. Build local uses your source." } else if installed {
                    "Update checks GitHub for the latest release. Repair uses this copy of Setup."
                } else {
                    "Builds the game on this PC from your own copy of Fight Night Champion."
                })
                .weak(),
            );
            ui.add_space(12.0);
            ui.add_enabled_ui(!self.running, |ui| {
                if !has_game {
                    ui.label("Your Fight Night Champion (Xbox 360): the .iso, or default.xex in your game folder");
                    ui.horizontal(|ui| {
                        let w = ui.available_width() - 90.0;
                        ui.add(
                            egui::TextEdit::singleline(&mut self.source)
                                .hint_text("Browse, or drop it on this window")
                                .desired_width(w),
                        );
                        if ui.button("Browse...").clicked()
                            && let Some(p) = rfd::FileDialog::new()
                                .set_title("Select your Fight Night Champion .iso, or default.xex")
                                .add_filter("Disc image or default.xex", &["iso", "xex"])
                                .pick_file()
                        {
                            self.source = p.to_string_lossy().into_owned();
                        }
                    });
                    ui.add_space(10.0);
                }

                ui.label("FNC Reborn folder");
                ui.horizontal(|ui| {
                    let w = ui.available_width() - 90.0;
                    if ui.add(egui::TextEdit::singleline(&mut self.dir).desired_width(w)).changed() {
                        let typed = self.dir.clone();
                        self.set_dir(self.dir());
                        self.dir = typed;
                    }
                    if ui.button("Browse...").clicked()
                        && let Some(d) = rfd::FileDialog::new().set_title("Choose the FNC Reborn folder").pick_folder()
                    {
                        self.set_dir(if pipeline::is_install_folder(&d) || is_empty_dir(&d) {
                            d
                        } else {
                            d.join("FNCReborn")
                        });
                    }
                });
                ui.add_space(10.0);

                ui.horizontal_wrapped(|ui| {
                    if ui.button("Add title update or DLC...").clicked()
                        && let Some(files) = rfd::FileDialog::new()
                            .set_title("Select your Title Update 2 and DLC packages")
                            .pick_files()
                    {
                        self.error = None;
                        for p in files {
                            match tu2::identify(&p) {
                                Ok(_) => self.add_file(p),
                                Err(e) => self.error = Some(e.to_string()),
                            }
                        }
                    }
                    ui.label(
                        RichText::new(match self.packages.len() {
                            0 => "Optional: your own Xbox 360 package files.".to_string(),
                            n => format!("{n} to add"),
                        })
                        .weak(),
                    );
                });
                if !self.licensed {
                    ui.add_space(10.0);
                    ui.horizontal_wrapped(|ui| {
                        ui.checkbox(&mut self.accept, "I accept the");
                        ui.hyperlink_to("Microsoft Visual Studio license terms", config::MS_LICENSE_URL);
                        ui.label("for the C++ libraries Setup downloads.");
                    });
                    ui.label(
                        RichText::new("Needs about 15 GB free and downloads 2.5 GB. The first build takes 15-60 minutes.")
                            .weak(),
                    );
                }
            });

            ui.add_space(12.0);
            if let Some(e) = &self.error {
                ui.colored_label(Color32::from_rgb(230, 110, 90), e);
                ui.add_space(6.0);
            }
            ui.horizontal(|ui| {
                let big = |t: &str| egui::Button::new(RichText::new(t).strong()).min_size([110.0, 30.0].into());
                if self.running {
                    if ui.add(big("Cancel")).clicked() {
                        self.cancel.store(true, Ordering::Relaxed);
                        self.status = "Cancelling...".into();
                    }
                } else {
                    if installed && ui.add(big("Update")).clicked() {
                        self.start(&ctx,true);
                    }
                    let local=if !installed {"Install"} else if checkout {"Build local"} else {"Repair"};
                    if ui.add(big(local)).clicked(){
                        self.start(&ctx,false);
                    }
                    if installed && ui.add(big("Play")).clicked() {
                        match platform::launch_game(&dir) {
                            Ok(()) => ctx.send_viewport_cmd(egui::ViewportCommand::Close),
                            Err(e) => self.error = Some(e.to_string()),
                        }
                    }
                }
                ui.toggle_value(&mut self.show_log, "Details");
            });
            ui.add_space(6.0);
            if self.running || self.result.is_some() {
                ui.label(RichText::new(&self.status).strong());
                let bar = match self.progress {
                    Some(p) => egui::ProgressBar::new(p).show_percentage(),
                    None if self.running => egui::ProgressBar::new(0.0).animate(true),
                    None => egui::ProgressBar::new(if matches!(self.result, Some(Ok(_))) { 1.0 } else { 0.0 }),
                };
                ui.add(bar);
                if let Some(Err(e)) = &self.result
                    && !e.contains("Cancelled")
                {
                    ui.colored_label(Color32::from_rgb(230, 110, 90), e);
                    ui.label(
                        RichText::new(
                            "Fix the problem and press the button again; finished steps are skipped. \
                             The full log is build\\setup.log in the FNC Reborn folder.",
                        )
                        .weak(),
                    );
                }
            }
            if self.show_log {
                ui.add_space(6.0);
                egui::ScrollArea::vertical().auto_shrink(false).stick_to_bottom(true).show(ui, |ui| {
                    for l in &self.log {
                        ui.label(RichText::new(l).monospace().size(11.0));
                    }
                });
            }
        });
    }
}

fn is_empty_dir(d: &std::path::Path) -> bool {
    std::fs::read_dir(d)
        .map(|mut rd| rd.next().is_none())
        .unwrap_or(true)
}
