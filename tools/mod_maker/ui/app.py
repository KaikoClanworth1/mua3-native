"""The Mod Maker window: a rail of pages (MAKE / LOOK / HELP), New / Open / Save, and on every MAKE page
Save as mod / Install into game / Test in game."""
import html
import os
import subprocess
import sys

from PySide6 import QtCore, QtGui, QtWidgets

from ..core import build, game, icons, install, project, textdb
from .icons_page import IconsPage
from .text_page import TextPage

Qt = QtCore.Qt
PROJ_FILTER = 'Mod Maker project (*.mua3proj)'
MOD_FILTER = 'MUA3 mod (*.mua3mod)'


class ModPage(QtWidgets.QWidget):
    """MAKE > Mod: name, author, version, description, target."""
    changed = QtCore.Signal()

    def __init__(self):
        super().__init__()
        self.proj = None
        form = QtWidgets.QFormLayout()
        self.name = QtWidgets.QLineEdit()
        self.author = QtWidgets.QLineEdit()
        self.version = QtWidgets.QLineEdit()
        self.desc = QtWidgets.QPlainTextEdit()
        self.desc.setFixedHeight(90)
        self.target = QtWidgets.QComboBox()
        self.target.addItem('Switch-compatible (also works on a Switch and emulators)', 'switch')
        self.target.addItem('PC port only (may use features only this port has)', 'port')
        self.folder = QtWidgets.QLabel()
        self.folder.setStyleSheet('color: gray')
        form.addRow('Mod name', self.name)
        form.addRow('', self.folder)
        form.addRow('Author', self.author)
        form.addRow('Version', self.version)
        form.addRow('Description', self.desc)
        form.addRow('Made for', self.target)
        intro = QtWidgets.QLabel(
            '<h2>Your mod</h2><p>A mod made here is an ordinary folder in the game\'s <b>mods</b> folder. The game '
            'loads it at start; turn it off or reorder it in <b>mods\\order.txt</b> or on the Installed mods page.'
            '</p><p>Pick what to change on the left. The project file (.mua3proj) keeps your changes so you can '
            'edit them later; a .mua3mod file is what you share with players.</p>')
        intro.setWordWrap(True)
        lay = QtWidgets.QVBoxLayout(self)
        lay.addWidget(intro)
        lay.addLayout(form)
        lay.addStretch(1)
        for w in (self.name, self.author, self.version):
            w.textEdited.connect(self._edited)
        self.desc.textChanged.connect(self._edited)
        self.target.currentIndexChanged.connect(self._edited)
        self._loading = False

    def load(self, proj):
        self._loading = True
        self.proj = proj
        self.name.setText(proj.name)
        self.author.setText(proj.author)
        self.version.setText(proj.version)
        self.desc.setPlainText(proj.description)
        self.target.setCurrentIndex(max(0, self.target.findData(proj.target)))
        self._loading = False
        self._folder()

    def _folder(self):
        self.folder.setText('Installs as mods\\%s' % project.safe_folder(self.proj.name))

    def _edited(self):
        if self._loading or not self.proj:
            return
        p = self.proj
        if p.name != self.name.text() and (not p.path or p.id == project.safe_id(p.name)):
            p.id = project.safe_id(self.name.text())  # the id follows the name until the project is saved
        p.name = self.name.text()
        p.author = self.author.text()
        p.version = self.version.text()
        p.description = self.desc.toPlainText()
        p.target = self.target.currentData()
        p.dirty = True
        self._folder()
        self.changed.emit()


class InstalledPage(QtWidgets.QWidget):
    """LOOK > Installed mods: the mods folder in load order, on/off, install a .mua3mod."""

    def __init__(self, win):
        super().__init__()
        self.win = win
        self.list = QtWidgets.QListWidget()
        self.list.itemChanged.connect(self._toggled)
        add = QtWidgets.QPushButton('Install a .mua3mod file…')
        add.clicked.connect(self.install_file)
        opn = QtWidgets.QPushButton('Open the mods folder')
        opn.clicked.connect(lambda: self.win.game and os.startfile(self.win.game.mods))
        ref = QtWidgets.QPushButton('Refresh')
        ref.clicked.connect(self.refresh)
        b = QtWidgets.QHBoxLayout()
        b.addWidget(add)
        b.addWidget(opn)
        b.addStretch(1)
        b.addWidget(ref)
        note = QtWidgets.QLabel('Mods lower in the list win when two change the same file. Changes apply the next '
                                'time the game starts.')
        note.setWordWrap(True)
        lay = QtWidgets.QVBoxLayout(self)
        lay.addWidget(QtWidgets.QLabel('<h2>Installed mods</h2>'))
        lay.addWidget(note)
        lay.addWidget(self.list, 1)
        lay.addLayout(b)
        self._loading = False

    def refresh(self):
        self._loading = True
        self.list.clear()
        g = self.win.game
        if g and os.path.isdir(g.mods):
            order = []
            p = os.path.join(g.mods, 'order.txt')
            if os.path.isfile(p):
                with open(p, encoding='utf-8-sig') as f:
                    order = [l.strip() for l in f if l.strip() and not l.lstrip().startswith('#')]
            names = [n.lstrip('-').strip() for n in order]
            folders = sorted(d for d in os.listdir(g.mods) if os.path.isdir(os.path.join(g.mods, d))
                             and not d.startswith('_'))
            for d in folders:
                if d not in names:
                    names.append(d)
                    order.append(d)
            for line, name in zip(order, names):
                if name not in folders:
                    continue
                man = install.read_manifest(os.path.join(g.mods, name))
                label = name + ('   v%s by %s' % (man.get('version', '?'), man.get('author') or '?') if man else '')
                it = QtWidgets.QListWidgetItem(label)
                it.setData(Qt.UserRole, name)
                it.setFlags(it.flags() | Qt.ItemIsUserCheckable)
                it.setCheckState(Qt.Unchecked if line.startswith('-') else Qt.Checked)
                if man:
                    it.setToolTip('Made with the Mod Maker (%s)' % man.get('made_with', ''))
                self.list.addItem(it)
        self._loading = False

    def _toggled(self, it):
        if not self._loading and self.win.game:
            install.add_to_order(self.win.game, it.data(Qt.UserRole), it.checkState() == Qt.Checked)

    def install_file(self):
        if not self.win.game:
            return
        path, _ = QtWidgets.QFileDialog.getOpenFileName(self, 'Install a mod', '', MOD_FILTER)
        if not path:
            return
        try:
            folder = install.install_file(self.win.game, path)
        except (install.InstallError, OSError, ValueError) as ex:
            QtWidgets.QMessageBox.warning(self, 'Install', str(ex))
            return
        self.win.status('Installed mods\\%s' % os.path.basename(folder))
        self.refresh()


class HelpPage(QtWidgets.QTextBrowser):
    def __init__(self):
        super().__init__()
        self.setOpenExternalLinks(True)
        self.setHtml(
            '<h2>MUA3 Mod Maker %s</h2>'
            '<p>Makes mods for Marvel Ultimate Alliance 3 (the native PC port, game version 4.0.1).</p>'
            '<h3>Text</h3><p>Every name, description and line of dialogue, in all nine languages. Pick a group on '
            'the left, or search all groups. Changed strings are yellow. Codes such as <b>%%s</b> or tags in '
            '&lt;&gt; are filled in by the game: keep the same ones in every language.</p>'
            '<h3>Icons</h3><p>Hero icons, ability icons, portraits, hero art, gallery and every menu texture. Drop '
            'a picture on "Your mod" (or use Replace); it is scaled to the texture\'s size and stored in the '
            'game\'s format. "Save the game\'s picture as PNG" gives a template at the exact size.</p>'
            '<h3>Coming next</h3><p>Ability tuning.</p>'
            '<h3>Your files</h3><p>The game\'s own files are never changed. Turning a mod off in the Installed mods '
            'page (or with a "-" in mods\\order.txt) undoes it.</p>' % project.VERSION)


class MainWindow(QtWidgets.QMainWindow):
    def __init__(self):
        super().__init__()
        self.settings = QtCore.QSettings('MUA3', 'ModMaker')
        self.game = None
        self.db = None
        self.proj = project.Project()
        self.problems = []

        self.rail = QtWidgets.QListWidget()
        self.rail.setFixedWidth(170)
        self.rail.setSpacing(1)
        self.stack = QtWidgets.QStackedWidget()
        self.mod_page = ModPage()
        self.text_page = TextPage(self)
        self.icons_page = IconsPage(self)
        self.installed = InstalledPage(self)
        pages = [('MAKE', None), ('Mod', self.mod_page), ('Text', self.text_page),
                 ('Icons', self.icons_page), ('Abilities (soon)', None),
                 ('LOOK', None), ('Installed mods', self.installed), ('HELP', None), ('Help', HelpPage())]
        for title, page in pages:
            it = QtWidgets.QListWidgetItem(title)
            if page is None:
                it.setFlags(Qt.NoItemFlags)
                if title.isupper():
                    f = it.font()
                    f.setBold(True)
                    f.setPointSize(f.pointSize() - 1)
                    it.setFont(f)
                    it.setForeground(QtGui.QColor(130, 130, 130))
                it.setData(Qt.UserRole, -1)
            else:
                it.setData(Qt.UserRole, self.stack.addWidget(page))
            self.rail.addItem(it)
        self.rail.currentItemChanged.connect(self._page)

        # Save as mod / Install into game / Test in game
        self.btn_save_mod = QtWidgets.QPushButton('Save as mod…')
        self.btn_save_mod.setToolTip('Write a .mua3mod file to share')
        self.btn_install = QtWidgets.QPushButton('Install into game')
        self.btn_install.setToolTip('Build the mod into the game\'s mods folder and turn it on')
        self.btn_test = QtWidgets.QPushButton('Test in game')
        self.btn_test.setToolTip('Install, then start the game')
        self.btn_save_mod.clicked.connect(self.save_mod)
        self.btn_install.clicked.connect(self.install)
        self.btn_test.clicked.connect(self.test)
        bar = QtWidgets.QHBoxLayout()
        bar.addStretch(1)
        for b in (self.btn_save_mod, self.btn_install, self.btn_test):
            bar.addWidget(b)
        right = QtWidgets.QWidget()
        rl = QtWidgets.QVBoxLayout(right)
        rl.setContentsMargins(0, 0, 0, 0)
        rl.addWidget(self.stack, 1)
        rl.addLayout(bar)
        central = QtWidgets.QWidget()
        cl = QtWidgets.QHBoxLayout(central)
        cl.addWidget(self.rail)
        cl.addWidget(right, 1)
        self.setCentralWidget(central)

        tb = self.addToolBar('File')
        tb.setMovable(False)
        for text, key, fn in (('New', QtGui.QKeySequence.New, self.new), ('Open…', QtGui.QKeySequence.Open,
                              self.open), ('Save', QtGui.QKeySequence.Save, self.save),
                              ('Save as…', QtGui.QKeySequence.SaveAs, self.save_as)):
            a = tb.addAction(text)
            a.setShortcut(key)
            a.triggered.connect(fn)
        tb.addSeparator()
        self.game_label = QtWidgets.QLabel()
        tb.addWidget(self.game_label)
        a = tb.addAction('Game folder…')
        a.triggered.connect(self.pick_game)

        self.problem_btn = QtWidgets.QPushButton()
        self.problem_btn.setFlat(True)
        self.problem_btn.clicked.connect(self.show_problems)
        self.statusBar().addPermanentWidget(self.problem_btn)

        self.mod_page.changed.connect(self.on_changed)
        self.text_page.changed.connect(self.on_changed)
        self.icons_page.changed.connect(self.on_changed)
        self.resize(1280, 860)
        self.rail.setCurrentRow(2)
        self.set_game(game.guess_install(self.settings.value('game')))
        self.load_project(self.proj)

    # --- game and project
    def set_game(self, folder):
        try:
            self.game = game.Game(folder) if folder else None
        except ValueError as ex:
            QtWidgets.QMessageBox.warning(self, 'Game folder', str(ex))
            self.game = None
        self.db = textdb.TextDB(self.game) if self.game else None
        self.idb = icons.IconDB(self.game) if self.game else None
        if self.game:
            self.settings.setValue('game', self.game.folder)
            self.game_label.setText('  Game: %s  ' % self.game.folder)
        else:
            self.game_label.setText('  No game folder: pick the folder that holds mua3.exe  ')
        self.text_page.set_data(self.db, self.proj)
        self.icons_page.set_data(self.idb, self.proj)
        self.installed.refresh()
        self.on_changed()

    def pick_game(self):
        d = QtWidgets.QFileDialog.getExistingDirectory(self, 'The folder that holds mua3.exe',
                                                       self.game.folder if self.game else '')
        if d:
            self.set_game(d)

    def load_project(self, proj):
        self.proj = proj
        self.mod_page.load(proj)
        self.text_page.set_data(self.db, proj)
        self.icons_page.set_project(proj)
        self.on_changed()

    def ask_save(self):
        if not self.proj.dirty:
            return True
        r = QtWidgets.QMessageBox.question(self, 'Mod Maker', 'Save the changes to "%s"?' % self.proj.name,
                                           QtWidgets.QMessageBox.Save | QtWidgets.QMessageBox.Discard |
                                           QtWidgets.QMessageBox.Cancel)
        if r == QtWidgets.QMessageBox.Save:
            return self.save()
        return r == QtWidgets.QMessageBox.Discard

    def new(self):
        if self.ask_save():
            self.load_project(project.Project())

    def open(self, path=None):
        if not self.ask_save():
            return
        if not path:
            path, _ = QtWidgets.QFileDialog.getOpenFileName(self, 'Open project', self.settings.value('projdir', ''),
                                                            PROJ_FILTER)
        if path:
            try:
                self.load_project(project.Project.load(path))
                self.settings.setValue('projdir', os.path.dirname(path))
            except (OSError, ValueError) as ex:
                QtWidgets.QMessageBox.warning(self, 'Open project', str(ex))

    def save(self):
        if not self.proj.path:
            return self.save_as()
        self.proj.save()
        self.on_changed()
        self.status('Saved %s' % self.proj.path)
        return True

    def save_as(self):
        start = os.path.join(self.settings.value('projdir', ''), project.safe_folder(self.proj.name) + '.mua3proj')
        path, _ = QtWidgets.QFileDialog.getSaveFileName(self, 'Save project', start, PROJ_FILTER)
        if not path:
            return False
        self.settings.setValue('projdir', os.path.dirname(path))
        self.proj.save(path)
        self.on_changed()
        self.status('Saved %s' % path)
        return True

    def closeEvent(self, ev):
        if self.ask_save():
            ev.accept()
        else:
            ev.ignore()

    # --- doctor, status
    def on_changed(self):
        self.problems = build.check(self.proj, self.db) if self.db else []
        red = sum(p.level == build.RED for p in self.problems)
        n = len(self.problems)
        self.problem_btn.setText('No problems' if not n else '%d problem%s%s' % (n, 's' if n > 1 else '',
                                                                                 ' (%d must be fixed)' % red if red else ''))
        self.problem_btn.setStyleSheet('color: %s' % ('#c03030' if red else '#b07000' if n else 'gray'))
        changes = self.proj.change_count()
        has_game = self.db is not None
        for b in (self.btn_save_mod, self.btn_install, self.btn_test):
            b.setEnabled(has_game and changes > 0)
        title = '%s%s - MUA3 Mod Maker' % (self.proj.name, ' *' if self.proj.dirty else '')
        if self.proj.path:
            title = '%s  [%s]' % (title, os.path.basename(self.proj.path))
        self.setWindowTitle(title)

    def status(self, text):
        self.statusBar().showMessage(text, 15000)

    def show_problems(self):
        if not self.problems:
            QtWidgets.QMessageBox.information(self, 'Mod doctor', 'No problems found.')
            return
        lines = ['<p><b>%s</b> %s</p>' % ('Must fix:' if p.level == build.RED else 'Check:', html.escape(p.text))
                 for p in self.problems]
        QtWidgets.QMessageBox.information(self, 'Mod doctor', ''.join(lines))

    def _ready(self):
        """Red problems block building; yellow ones are confirmed once."""
        self.on_changed()
        red = [p for p in self.problems if p.level == build.RED]
        if red:
            QtWidgets.QMessageBox.warning(self, 'Mod doctor', 'Fix these first:\n\n' + '\n'.join(p.text for p in red))
            return False
        yellow = [p for p in self.problems if p.level == build.YELLOW]
        if yellow:
            r = QtWidgets.QMessageBox.question(self, 'Mod doctor', 'Continue anyway?\n\n' +
                                               '\n'.join(p.text for p in yellow[:12]) +
                                               ('\n...' if len(yellow) > 12 else ''))
            return r == QtWidgets.QMessageBox.Yes
        return True

    # --- Save as mod / Install / Test
    def save_mod(self):
        if not self._ready():
            return
        start = os.path.join(self.settings.value('moddir', ''), project.safe_folder(self.proj.name) + '.mua3mod')
        path, _ = QtWidgets.QFileDialog.getSaveFileName(self, 'Save as mod', start, MOD_FILTER)
        if path:
            self.settings.setValue('moddir', os.path.dirname(path))
            files = install.export(self.proj, self.db, path)
            self.status('Wrote %s (%d game files)' % (path, len(files)))

    def install(self):
        if not self._ready():
            return False
        try:
            folder, files = install.install(self.proj, self.db)
        except (install.InstallError, OSError) as ex:
            QtWidgets.QMessageBox.warning(self, 'Install into game', str(ex))
            return False
        self.installed.refresh()
        self.status('Installed into mods\\%s (%d game files). Restart the game to see it.'
                    % (os.path.basename(folder), len(files)))
        return True

    def test(self):
        if not self.install():
            return
        if not os.path.isfile(self.game.exe):
            QtWidgets.QMessageBox.warning(self, 'Test in game', 'mua3.exe is not in %s' % self.game.folder)
            return
        flags = getattr(subprocess, 'DETACHED_PROCESS', 0) | getattr(subprocess, 'CREATE_NEW_PROCESS_GROUP', 0)
        subprocess.Popen([self.game.exe], cwd=self.game.folder, creationflags=flags, close_fds=True)
        self.status('Started the game with your mod. If the game was already running, restart it.')

    def _page(self, cur, _prev):
        if cur is None:
            return
        i = cur.data(Qt.UserRole)
        if i is None or i < 0:
            return
        self.stack.setCurrentIndex(i)
        if self.stack.currentWidget() is self.installed:
            self.installed.refresh()


def main(argv=None):
    argv = argv if argv is not None else sys.argv
    app = QtWidgets.QApplication(argv)
    app.setApplicationName('MUA3 Mod Maker')
    app.setStyle('Fusion')
    w = MainWindow()
    if len(argv) > 1 and argv[1].lower().endswith('.mua3proj'):
        w.open(argv[1])
    w.show()
    return app.exec()
