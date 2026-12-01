"""MAKE > Text: every string of the game in every language, edited per string."""
from PySide6 import QtCore, QtGui, QtWidgets

from ..core import textdb
from mua3_formats.mes import LANG_NAMES

Qt = QtCore.Qt
CHANGED_BG = QtGui.QColor(255, 200, 60, 70)
ADDED_BG = QtGui.QColor(80, 200, 120, 70)


def one_line(s):
    return s.replace('\r', '').replace('\n', ' ↵ ')


class Row:
    """A table row: a base string (index >= 0) or a string the project adds (added = its dict)."""
    __slots__ = ('group', 'index', 'added')

    def __init__(self, group, index=-1, added=None):
        self.group, self.index, self.added = group, index, added


class TextModel(QtCore.QAbstractTableModel):
    def __init__(self, page):
        super().__init__()
        self.page = page
        self.rows = []
        self.second = 'fra'

    def headers(self):
        return ['Group', '#', 'English', LANG_NAMES[self.second]]

    def rowCount(self, parent=QtCore.QModelIndex()):
        return 0 if parent.isValid() else len(self.rows)

    def columnCount(self, parent=QtCore.QModelIndex()):
        return 4

    def headerData(self, s, o, role=Qt.DisplayRole):
        if o == Qt.Horizontal and role == Qt.DisplayRole:
            return self.headers()[s]
        return None

    def text(self, row, lang):
        p, db = self.page.proj, self.page.db
        if row.added is not None:
            t = row.added['text']
            return t.get(lang) or ''
        e = p.edited(row.group, row.index, lang)
        return e if e is not None else db.group(row.group).text(row.index, lang)

    def changed(self, row):
        if row.added is not None:
            return True
        return str(row.index + 1) in self.page.proj.text.get(row.group, {}).get('edit', {})

    def data(self, idx, role=Qt.DisplayRole):
        row = self.rows[idx.row()]
        c = idx.column()
        if role in (Qt.DisplayRole, Qt.ToolTipRole):
            if c == 0:
                return row.group
            if c == 1:
                if row.added is not None:
                    return 'new %08x' % row.added['hash']
                return str(row.index + 1)
            s = self.text(row, 'eng' if c == 2 else self.second)
            return one_line(s) if role == Qt.DisplayRole else s
        if role == Qt.BackgroundRole and self.changed(row):
            return ADDED_BG if row.added is not None else CHANGED_BG
        return None

    def set_rows(self, rows):
        self.beginResetModel()
        self.rows = rows
        self.endResetModel()

    def refresh_row(self, r):
        self.dataChanged.emit(self.index(r, 0), self.index(r, 3))


class LangEdit(QtWidgets.QWidget):
    """One language's text of the selected string, with its base text and a Reset button."""
    edited = QtCore.Signal(str, str)

    def __init__(self, lang):
        super().__init__()
        self.lang = lang
        lay = QtWidgets.QGridLayout(self)
        lay.setContentsMargins(0, 0, 0, 0)
        self.label = QtWidgets.QLabel(LANG_NAMES[lang])
        self.label.setMinimumWidth(150)
        self.edit = QtWidgets.QPlainTextEdit()
        self.edit.setTabChangesFocus(True)
        self.edit.setFixedHeight(48)
        self.reset = QtWidgets.QToolButton()
        self.reset.setText('Reset')
        self.reset.setToolTip('Back to the game\'s text')
        lay.addWidget(self.label, 0, 0, Qt.AlignTop)
        lay.addWidget(self.edit, 0, 1)
        lay.addWidget(self.reset, 0, 2, Qt.AlignTop)
        self.base = ''
        self._loading = False
        self.edit.textChanged.connect(self._changed)
        self.reset.clicked.connect(lambda: self.edit.setPlainText(self.base))

    def load(self, text, base, is_added):
        self._loading = True
        self.base = base
        self.edit.setPlainText(text)
        self.edit.setToolTip('Game text:\n' + base if not is_added else '')
        self.reset.setVisible(not is_added)
        self._loading = False
        self._mark()

    def _mark(self):
        changed = self.edit.toPlainText() != self.base
        self.label.setText(('● ' if changed else '') + LANG_NAMES[self.lang])

    def _changed(self):
        if not self._loading:
            self._mark()
            self.edited.emit(self.lang, self.edit.toPlainText())


class TextPage(QtWidgets.QWidget):
    changed = QtCore.Signal()

    def __init__(self, win):
        super().__init__()
        self.win = win
        self.db = None
        self.proj = None
        self.current = None

        # left: groups
        self.groups = QtWidgets.QTreeWidget()
        self.groups.setHeaderHidden(True)
        self.groups.setMinimumWidth(220)
        self.groups.currentItemChanged.connect(lambda *_: self.fill())

        # top: search
        self.search = QtWidgets.QLineEdit()
        self.search.setPlaceholderText('Search text, in every language (Enter)')
        self.search.setClearButtonEnabled(True)
        self.search.returnPressed.connect(self.fill)
        self.everywhere = QtWidgets.QCheckBox('All groups')
        self.everywhere.toggled.connect(self.fill)
        self.only_changed = QtWidgets.QCheckBox('Only my changes')
        self.only_changed.toggled.connect(self.fill)
        self.second = QtWidgets.QComboBox()
        for L in textdb.LANGS[1:]:
            self.second.addItem(LANG_NAMES[L], L)
        self.second.currentIndexChanged.connect(self._second_changed)
        top = QtWidgets.QHBoxLayout()
        top.addWidget(self.search, 1)
        top.addWidget(self.everywhere)
        top.addWidget(self.only_changed)
        top.addWidget(QtWidgets.QLabel('Second column:'))
        top.addWidget(self.second)

        # table
        self.model = TextModel(self)
        self.table = QtWidgets.QTableView()
        self.table.setModel(self.model)
        self.table.setSelectionBehavior(QtWidgets.QAbstractItemView.SelectRows)
        self.table.setSelectionMode(QtWidgets.QAbstractItemView.SingleSelection)
        self.table.setEditTriggers(QtWidgets.QAbstractItemView.NoEditTriggers)
        self.table.verticalHeader().hide()
        self.table.verticalHeader().setDefaultSectionSize(22)
        hh = self.table.horizontalHeader()
        hh.setSectionResizeMode(0, QtWidgets.QHeaderView.ResizeToContents)
        hh.setSectionResizeMode(1, QtWidgets.QHeaderView.ResizeToContents)
        hh.setSectionResizeMode(2, QtWidgets.QHeaderView.Stretch)
        hh.setSectionResizeMode(3, QtWidgets.QHeaderView.Stretch)
        self.table.selectionModel().currentRowChanged.connect(lambda cur, _: self.select(cur.row()))
        self.count = QtWidgets.QLabel()

        # editor
        self.title = QtWidgets.QLabel('Pick a string to edit it.')
        self.title.setStyleSheet('font-weight: bold')
        self.codes = QtWidgets.QLabel()
        self.codes.setWordWrap(True)
        self.codes.setStyleSheet('color: #b07000')
        self.edits = {}
        ed = QtWidgets.QWidget()
        el = QtWidgets.QVBoxLayout(ed)
        el.setContentsMargins(0, 0, 0, 0)
        for L in textdb.LANGS:
            w = LangEdit(L)
            w.edited.connect(self._edited)
            self.edits[L] = w
            el.addWidget(w)
        el.addStretch(1)
        scroll = QtWidgets.QScrollArea()
        scroll.setWidget(ed)
        scroll.setWidgetResizable(True)
        self.fill_btn = QtWidgets.QPushButton('Copy English to the other languages')
        self.fill_btn.setToolTip('For names that are the same everywhere. Languages you changed yourself stay.')
        self.fill_btn.clicked.connect(self.copy_english)
        self.add_btn = QtWidgets.QPushButton('New string…')
        self.add_btn.setToolTip('A string the game does not have, for new abilities or heroes (they refer to it by '
                                'its hash).')
        self.add_btn.clicked.connect(self.add_string)
        self.del_btn = QtWidgets.QPushButton('Remove new string')
        self.del_btn.clicked.connect(self.remove_string)
        btns = QtWidgets.QHBoxLayout()
        btns.addWidget(self.fill_btn)
        btns.addStretch(1)
        btns.addWidget(self.add_btn)
        btns.addWidget(self.del_btn)
        editor = QtWidgets.QWidget()
        evl = QtWidgets.QVBoxLayout(editor)
        evl.setContentsMargins(0, 0, 0, 0)
        evl.addWidget(self.title)
        evl.addWidget(self.codes)
        evl.addWidget(scroll, 1)
        evl.addLayout(btns)

        mid = QtWidgets.QWidget()
        ml = QtWidgets.QVBoxLayout(mid)
        ml.setContentsMargins(0, 0, 0, 0)
        ml.addLayout(top)
        ml.addWidget(self.table, 1)
        ml.addWidget(self.count)
        vsplit = QtWidgets.QSplitter(Qt.Vertical)
        vsplit.addWidget(mid)
        vsplit.addWidget(editor)
        vsplit.setSizes([420, 380])
        hsplit = QtWidgets.QSplitter()
        hsplit.addWidget(self.groups)
        hsplit.addWidget(vsplit)
        hsplit.setSizes([240, 900])
        lay = QtWidgets.QVBoxLayout(self)
        lay.addWidget(hsplit)
        self.select(-1)

    # --- data
    def set_data(self, db, proj):
        self.db, self.proj = db, proj
        self.groups.clear()
        if not db:
            self.model.set_rows([])
            return
        cats = {}
        for name in db.names:
            cat = textdb.group_category(name)
            parent = cats.get(cat)
            if parent is None:
                parent = cats[cat] = QtWidgets.QTreeWidgetItem([cat])
                parent.setFlags(parent.flags() & ~Qt.ItemIsSelectable)
                self.groups.addTopLevelItem(parent)
            it = QtWidgets.QTreeWidgetItem([name.replace('_', ' ')])
            it.setData(0, Qt.UserRole, name)
            parent.addChild(it)
        cats.get('Game').setExpanded(True)
        self.mark_groups()
        for i in range(cats['Game'].childCount()):
            if cats['Game'].child(i).data(0, Qt.UserRole) == 'Character':
                self.groups.setCurrentItem(cats['Game'].child(i))
        self.fill()

    def mark_groups(self):
        for i in range(self.groups.topLevelItemCount()):
            top = self.groups.topLevelItem(i)
            for j in range(top.childCount()):
                it = top.child(j)
                name = it.data(0, Qt.UserRole)
                ed = self.proj.text.get(name) if self.proj else None
                n = (sum(len(v) for v in ed.get('edit', {}).values()) + len(ed.get('add', []))) if ed else 0
                f = it.font(0)
                f.setBold(bool(n))
                it.setFont(0, f)
                it.setText(0, name.replace('_', ' ') + ('  (%d)' % n if n else ''))

    def _group_name(self):
        it = self.groups.currentItem()
        return it.data(0, Qt.UserRole) if it else None

    def fill(self):
        if not self.db:
            return
        q = self.search.text().strip().lower()
        if self.everywhere.isChecked():
            names = self.db.names
            if q:
                QtWidgets.QApplication.setOverrideCursor(Qt.WaitCursor)
        else:
            names = [n for n in [self._group_name()] if n]
        rows = []
        try:
            for name in names:
                g = self.db.group(name)
                ed = self.proj.text.get(name, {})
                for i in range(g.count):
                    rows.append(Row(name, i))
                for a in ed.get('add', []):
                    rows.append(Row(name, added=a))
        finally:
            if self.everywhere.isChecked() and q:
                QtWidgets.QApplication.restoreOverrideCursor()
        if self.only_changed.isChecked():
            rows = [r for r in rows if self.model.changed(r)]
        if q:
            rows = [r for r in rows if any(q in self.model.text(r, L).lower() for L in textdb.LANGS)
                    or (q.isdigit() and r.added is None and str(r.index + 1) == q)]
        self.table.setColumnHidden(0, not self.everywhere.isChecked())
        self.model.set_rows(rows)
        self.count.setText('%d strings' % len(rows))
        self.select(-1)

    def _second_changed(self):
        self.model.second = self.second.currentData()
        self.model.headerDataChanged.emit(Qt.Horizontal, 0, 3)
        self.model.set_rows(self.model.rows)

    # --- editor
    def select(self, r):
        self.current = self.model.rows[r] if 0 <= r < len(self.model.rows) else None
        row = self.current
        for w in self.edits.values():
            w.setEnabled(row is not None)
        self.fill_btn.setEnabled(row is not None)
        self.del_btn.setVisible(row is not None and row.added is not None)
        self.add_btn.setEnabled(self.db is not None and (row is not None or self._group_name() is not None))
        if row is None:
            self.title.setText('Pick a string to edit it.')
            self.codes.clear()
            for w in self.edits.values():
                w.load('', '', True)
            return
        g = self.db.group(row.group)
        if row.added is not None:
            self.title.setText('%s: new string, hash %08x (%d)' % (row.group, row.added['hash'], row.added['hash']))
        else:
            self.title.setText('%s #%d   hash %08x' % (row.group, row.index + 1, g.hashes[row.index])
                               if row.index < len(g.hashes) else '%s #%d' % (row.group, row.index + 1))
        for L, w in self.edits.items():
            base = '' if row.added is not None else g.text(row.index, L)
            w.load(self.model.text(row, L), base, row.added is not None)
        c = textdb.codes(self.model.text(row, 'eng') if row.added is not None else g.text(row.index, 'eng'))
        self.codes.setText('Keep these codes in every language: ' + '  '.join(c) if c else '')

    def _edited(self, lang, value):
        row = self.current
        if row is None:
            return
        if row.added is not None:
            row.added['text'][lang] = value
            self.proj.dirty = True
        else:
            self.proj.set_text(self.db, row.group, row.index, lang, value)
        self.model.refresh_row(self.model.rows.index(row))
        self.mark_groups()
        self.changed.emit()

    def copy_english(self):
        row = self.current
        if row is None:
            return
        eng = self.edits['eng'].edit.toPlainText()
        for L, w in self.edits.items():
            if L != 'eng' and w.edit.toPlainText() == w.base:
                w.edit.setPlainText(eng)

    def add_string(self):
        group = self.current.group if self.current else self._group_name()
        if not group:
            return
        text, ok = QtWidgets.QInputDialog.getMultiLineText(
            self, 'New string', 'English text of the new string in "%s":' % group.replace('_', ' '))
        if not ok or not text.strip():
            return
        h = self.proj.add_string(self.db, group, {'eng': text})
        self.fill()
        for r, row in enumerate(self.model.rows):
            if row.added is not None and row.added['hash'] == h:
                self.table.selectRow(r)
        self.mark_groups()
        self.changed.emit()

    def remove_string(self):
        row = self.current
        if row is not None and row.added is not None:
            self.proj.remove_added(row.group, row.added['hash'])
            self.fill()
            self.mark_groups()
            self.changed.emit()
