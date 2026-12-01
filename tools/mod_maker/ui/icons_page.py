"""MAKE > Icons: every UI texture of the game (hero icons, ability icons, portraits, art, menus), replaceable
with your own pictures."""
import io
import os

from PIL import Image
from PySide6 import QtCore, QtGui, QtWidgets

from ..core import icons, texcodec

Qt = QtCore.Qt
THUMB = 96
IMAGE_FILTER = 'Pictures (*.png *.jpg *.jpeg *.bmp *.webp *.tga)'


def to_qimage(img):
    img = img.convert('RGBA')
    data = img.tobytes('raw', 'RGBA')
    q = QtGui.QImage(data, img.width, img.height, img.width * 4, QtGui.QImage.Format_RGBA8888)
    return q.copy()


def checker(w, h, cell=8):
    pm = QtGui.QPixmap(w, h)
    pm.fill(QtGui.QColor(200, 200, 200))
    p = QtGui.QPainter(pm)
    for y in range(0, h, cell):
        for x in range(0, w, cell):
            if (x // cell + y // cell) % 2:
                p.fillRect(x, y, cell, cell, QtGui.QColor(235, 235, 235))
    p.end()
    return pm


def on_checker(qimg, size, mark=False):
    """A square pixmap of `size` with the image scaled in, over a checkerboard (transparency shows)."""
    pm = checker(size, size)
    p = QtGui.QPainter(pm)
    p.setRenderHint(QtGui.QPainter.SmoothPixmapTransform)
    s = qimg.scaled(size, size, Qt.KeepAspectRatio, Qt.SmoothTransformation)
    p.drawImage((size - s.width()) // 2, (size - s.height()) // 2, s)
    if mark:
        p.setPen(QtGui.QPen(QtGui.QColor(255, 170, 0), 4))
        p.drawRect(2, 2, size - 4, size - 4)
    p.end()
    return pm


class Preview(QtWidgets.QLabel):
    dropped = QtCore.Signal(str)

    def __init__(self, title):
        super().__init__()
        self.title = title
        self.setAlignment(Qt.AlignCenter)
        self.setMinimumSize(220, 220)
        self.setAcceptDrops(True)
        self.setFrameShape(QtWidgets.QFrame.StyledPanel)
        self.setText(title)

    def show_image(self, qimg):
        if qimg is None:
            self.setPixmap(QtGui.QPixmap())
            self.setText(self.title)
        else:
            self.setPixmap(on_checker(qimg, min(self.width(), self.height()) - 8))

    def dragEnterEvent(self, e):
        if e.mimeData().hasUrls():
            e.acceptProposedAction()

    def dropEvent(self, e):
        for u in e.mimeData().urls():
            if u.isLocalFile():
                self.dropped.emit(u.toLocalFile())
                break


class IconsPage(QtWidgets.QWidget):
    changed = QtCore.Signal()

    def __init__(self, win):
        super().__init__()
        self.win = win
        self.idb = None
        self.proj = None
        self.refs = []
        self.current = None
        self._pending = []
        self._orig_cache = {}

        self.tree = QtWidgets.QTreeWidget()
        self.tree.setHeaderHidden(True)
        self.tree.setMinimumWidth(230)
        self.tree.currentItemChanged.connect(lambda *_: self.fill())

        self.search = QtWidgets.QLineEdit()
        self.search.setPlaceholderText('Filter by texture name')
        self.search.setClearButtonEnabled(True)
        self.search.textChanged.connect(self.apply_filter)
        self.only_changed = QtWidgets.QCheckBox('Only my changes')
        self.only_changed.toggled.connect(self.fill)
        top = QtWidgets.QHBoxLayout()
        top.addWidget(self.search, 1)
        top.addWidget(self.only_changed)

        self.grid = QtWidgets.QListWidget()
        self.grid.setViewMode(QtWidgets.QListView.IconMode)
        self.grid.setIconSize(QtCore.QSize(THUMB, THUMB))
        self.grid.setGridSize(QtCore.QSize(THUMB + 40, THUMB + 38))
        self.grid.setResizeMode(QtWidgets.QListView.Adjust)
        self.grid.setMovement(QtWidgets.QListView.Static)
        self.grid.setUniformItemSizes(True)
        self.grid.setWordWrap(True)
        self.grid.currentRowChanged.connect(self.select)
        self.count = QtWidgets.QLabel()

        # details
        self.info = QtWidgets.QLabel('Pick a texture.')
        self.info.setWordWrap(True)
        self.info.setTextInteractionFlags(Qt.TextSelectableByMouse)
        self.orig = Preview('Game')
        self.new = Preview('Drop a picture here')
        self.new.dropped.connect(self.replace_from)
        self.orig.dropped.connect(self.replace_from)
        self.mode = QtWidgets.QComboBox()
        self.mode.addItem('Fit (whole picture, transparent edges)', 'fit')
        self.mode.addItem('Fill (cover, crop the edges)', 'fill')
        self.mode.addItem('Stretch', 'stretch')
        self.all_langs = QtWidgets.QCheckBox('Same change in every language\'s copy')
        self.all_langs.setChecked(True)
        self.btn_replace = QtWidgets.QPushButton('Replace with a picture\u2026')
        self.btn_replace.clicked.connect(lambda: self.replace_from(None))
        self.btn_export = QtWidgets.QPushButton('Save the game\'s picture as PNG\u2026')
        self.btn_export.setToolTip('A template at the exact size to paint over')
        self.btn_export.clicked.connect(self.export_png)
        self.btn_reset = QtWidgets.QPushButton('Back to the game\'s picture')
        self.btn_reset.clicked.connect(self.reset)
        pv = QtWidgets.QHBoxLayout()
        for title, w in (('Game', self.orig), ('Your mod', self.new)):
            col = QtWidgets.QVBoxLayout()
            col.addWidget(QtWidgets.QLabel('<b>%s</b>' % title))
            col.addWidget(w, 1)
            pv.addLayout(col)
        form = QtWidgets.QFormLayout()
        form.addRow('Scaling', self.mode)
        form.addRow('', self.all_langs)
        det = QtWidgets.QWidget()
        dl = QtWidgets.QVBoxLayout(det)
        dl.addWidget(self.info)
        dl.addLayout(pv, 1)
        dl.addLayout(form)
        b = QtWidgets.QHBoxLayout()
        b.addWidget(self.btn_replace)
        b.addWidget(self.btn_export)
        b.addWidget(self.btn_reset)
        dl.addLayout(b)

        mid = QtWidgets.QWidget()
        ml = QtWidgets.QVBoxLayout(mid)
        ml.setContentsMargins(0, 0, 0, 0)
        ml.addLayout(top)
        ml.addWidget(self.grid, 1)
        ml.addWidget(self.count)
        split = QtWidgets.QSplitter()
        split.addWidget(self.tree)
        split.addWidget(mid)
        split.addWidget(det)
        split.setSizes([230, 560, 480])
        lay = QtWidgets.QVBoxLayout(self)
        lay.addWidget(split)
        self.timer = QtCore.QTimer(self)
        self.timer.setInterval(0)
        self.timer.timeout.connect(self._load_some)
        self.select(-1)

    # --- data
    def set_data(self, idb, proj):
        self.idb, self.proj = idb, proj
        self._orig_cache.clear()
        self.tree.clear()
        if not idb:
            self.grid.clear()
            return
        first = None
        for cat, folders in idb.categories():
            top = QtWidgets.QTreeWidgetItem([cat])
            top.setData(0, Qt.UserRole, None)
            self.tree.addTopLevelItem(top)
            for f in folders:
                it = QtWidgets.QTreeWidgetItem([f])
                it.setData(0, Qt.UserRole, f)
                top.addChild(it)
                if first is None:
                    first = it
            top.setExpanded(cat in ('Hero icons', 'Ability icons', 'Dialogue portraits'))
        self.mark_tree()
        if first:
            self.tree.setCurrentItem(first)

    def set_project(self, proj):
        self.proj = proj
        self.mark_tree()
        self.fill()

    def mark_tree(self):
        changed = {}
        for rel, texs in (self.proj.icons.items() if self.proj else []):
            folder = rel.split('/')[2] if rel.count('/') >= 3 else ''
            changed[folder] = changed.get(folder, 0) + len(texs)
        for i in range(self.tree.topLevelItemCount()):
            top = self.tree.topLevelItem(i)
            for j in range(top.childCount()):
                it = top.child(j)
                f = it.data(0, Qt.UserRole)
                n = changed.get(f, 0)
                it.setText(0, f + ('  (%d)' % n if n else ''))
                font = it.font(0)
                font.setBold(bool(n))
                it.setFont(0, font)

    def fill(self):
        self.timer.stop()
        self.grid.clear()
        self.refs = []
        if not self.idb:
            return
        if self.only_changed.isChecked():
            for rel, texs in sorted(self.proj.icons.items()):
                k = self.idb.kslt(rel)
                for name in texs:
                    t = k.find(name)
                    if t is not None:
                        self.refs.append(icons.TexRef(rel, t, None))
        else:
            it = self.tree.currentItem()
            folder = it.data(0, Qt.UserRole) if it else None
            if not folder:
                self.count.setText('Pick a folder on the left.')
                self.select(-1)
                return
            self.refs = self.idb.textures(folder)
        blank = QtGui.QIcon(checker(THUMB, THUMB))
        for r in self.refs:
            li = QtWidgets.QListWidgetItem(blank, r.name)
            li.setToolTip('%s\n%s  %dx%d %s' % (r.rel, r.name, r.width, r.height, r.kind or '(not editable)'))
            self.grid.addItem(li)
        self._pending = list(range(len(self.refs)))
        self.timer.start()
        self.apply_filter()
        self.select(-1)

    def _load_some(self):
        """Decodes thumbnails a few at a time so the window stays responsive."""
        for _ in range(6):
            if not self._pending:
                self.timer.stop()
                return
            i = self._pending.pop(0)
            if i < self.grid.count():
                self.grid.item(i).setIcon(QtGui.QIcon(self.thumb(self.refs[i])))

    def original(self, r):
        key = (r.rel, r.name)
        q = self._orig_cache.get(key)
        if q is None and r.kind:
            img = texcodec.decode(r.kind, self.idb.pixels(r), r.width, r.height)
            q = self._orig_cache[key] = to_qimage(img)
        return q

    def modded(self, r):
        png = self.proj.icon_png(r.rel, r.name) if self.proj else None
        if not png:
            return None
        return QtGui.QImage.fromData(png)

    def thumb(self, r):
        m = self.modded(r)
        q = m if m is not None else self.original(r)
        if q is None:
            pm = checker(THUMB, THUMB)
            return pm
        return on_checker(q, THUMB, mark=m is not None)

    def apply_filter(self):
        q = self.search.text().strip().lower()
        shown = 0
        for i, r in enumerate(self.refs):
            hide = bool(q) and q not in r.name.lower()
            self.grid.item(i).setHidden(hide)
            shown += not hide
        self.count.setText('%d textures' % shown)

    # --- details
    def select(self, i):
        self.current = self.refs[i] if 0 <= i < len(self.refs) else None
        r = self.current
        ok = r is not None and r.kind is not None
        for w in (self.btn_replace, self.btn_export, self.mode):
            w.setEnabled(ok)
        if r is None:
            self.info.setText('Pick a texture. Drop a picture on "Your mod" to replace it.')
            self.orig.show_image(None)
            self.new.show_image(None)
            self.btn_reset.setEnabled(False)
            self.all_langs.setVisible(False)
            return
        copies = self.idb.language_copies(r)
        self.all_langs.setVisible(bool(copies))
        e = self.proj.icon(r.rel, r.name)
        self.info.setText('<b>%s</b><br>%s<br>%d x %d, %s%s%s' % (
            r.name, r.rel, r.width, r.height, r.kind or 'format not supported yet',
            ('<br>Also in %d other languages' % len(copies)) if copies else '',
            ('<br>Replaced with: %s' % e['source']) if e and e.get('source') else ''))
        self.orig.show_image(self.original(r))
        self.new.show_image(self.modded(r))
        self.btn_reset.setEnabled(e is not None)

    def _targets(self, r):
        out = [r]
        if self.all_langs.isVisible() and self.all_langs.isChecked():
            out += self.idb.language_copies(r)
        return out

    def replace_from(self, path):
        r = self.current
        if r is None or r.kind is None:
            return
        if not path:
            path, _ = QtWidgets.QFileDialog.getOpenFileName(self, 'Picture for %s' % r.name,
                                                            self.win.settings.value('imgdir', ''), IMAGE_FILTER)
            if not path:
                return
            self.win.settings.setValue('imgdir', os.path.dirname(path))
        try:
            img = texcodec.fit(Image.open(path), r.width, r.height, self.mode.currentData())
        except (OSError, ValueError) as ex:
            QtWidgets.QMessageBox.warning(self, 'Replace', 'Cannot read %s:\n%s' % (path, ex))
            return
        buf = io.BytesIO()
        img.save(buf, 'PNG', optimize=True)
        for t in self._targets(r):
            self.proj.set_icon(self.idb.game, t.rel, t.name, buf.getvalue(), os.path.basename(path))
        self._after_edit()

    def reset(self):
        r = self.current
        if r is None:
            return
        for t in self._targets(r):
            self.proj.reset_icon(t.rel, t.name)
        self._after_edit()

    def _after_edit(self):
        i = self.grid.currentRow()
        if 0 <= i < len(self.refs):
            self.grid.item(i).setIcon(QtGui.QIcon(self.thumb(self.refs[i])))
        self.select(i)
        self.mark_tree()
        self.changed.emit()

    def export_png(self):
        r = self.current
        if r is None or r.kind is None:
            return
        path, _ = QtWidgets.QFileDialog.getSaveFileName(
            self, 'Save the game\'s picture', os.path.join(self.win.settings.value('imgdir', ''), r.name + '.png'),
            'PNG (*.png)')
        if path:
            texcodec.decode(r.kind, self.idb.pixels(r), r.width, r.height).save(path)
            self.win.status('Saved %s (%dx%d)' % (path, r.width, r.height))
