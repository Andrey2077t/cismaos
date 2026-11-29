// Cisma Disk - Cisma OS
// Analisador de espaco em disco: o que mais pesa, programas grandes, arquivos grandes e limpeza.
//
// O desenho e o Display UI original do Andrey (Win32/GDI+), portado para Qt6 Widgets. Tudo e desenhado numa
// tela-base de 1536x1024 e escalado para o tamanho da janela, entao o layout fica igual ao desenho em qualquer
// resolucao. Os dados sao reais:
//   - disco:      QStorageInfo da raiz (/)
//   - categorias: varredura da pasta pessoal (thread propria, so le; nunca segue links simbolicos)
//   - programas:  backend do desinstalador (/usr/lib/cisma-os/cisma_uninstall.py list|plan)
//   - remocao:    apt-helper via pkexec (a mesma regra de protecao do "Desinstalar Programas")
//   - arquivos:   maiores arquivos acima do limite escolhido; apagar = mover para a lixeira, sempre com confirmacao
//   - limpeza:    so arquivos do proprio usuario (cache, miniaturas, lixeira). Nada que precise de root.
//
// Compilar:  g++ -std=c++17 -O2 -fPIC cisma_disk.cpp -o cisma-disk $(pkg-config --cflags --libs Qt6Widgets)
// Uso:       cisma-disk [--dry-run] [--version]
//            --dry-run : nada e removido/apagado (so simula)
//            --grab ARQUIVO.png [--page N] : espera a analise, salva uma imagem da janela e sai (testes)
//            --selftest : autoteste das formatacoes
// Teste fora do sistema instalado: CISMA_LIB_DIR=pkg/cisma-os-base/root/usr/lib/cisma-os ./cisma-disk --dry-run

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFontMetricsF>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLinearGradient>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QPixmap>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRadialGradient>
#include <QScreen>
#include <QSettings>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QUrl>
#include <QWheelEvent>
#include <QWidget>
#include <QWindow>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include <dirent.h>
#include <sys/stat.h>

static const char *kVersion = "1.0.0";
static const double W0 = 1536.0, H0 = 1024.0; // espaco logico (tamanho do desenho original)
static bool gDryRun = false;
static std::atomic<bool> gCancel{false};

static QString libDir()
{
    const QByteArray e = qgetenv("CISMA_LIB_DIR");
    return e.isEmpty() ? QStringLiteral("/usr/lib/cisma-os") : QString::fromLocal8Bit(e);
}

// ----------------------------------------------------------------------------
// Formatacao (padrao brasileiro: virgula decimal, GB/MB como no desinstalador)
// ----------------------------------------------------------------------------
static QString num(double v, int dec) { return QString::number(v, 'f', dec).replace('.', ','); }

static QString fmtSize(qint64 b, int gbDec = 2)
{
    const double kb = b / 1024.0, mb = kb / 1024.0, gb = mb / 1024.0;
    if (gb >= 1.0)
        return num(gb, gbDec) + " GB";
    if (mb >= 1.0)
        return QString::number(qRound(mb)) + " MB";
    if (kb >= 1.0)
        return QString::number(qRound(kb)) + " KB";
    return QString::number(qMax<qint64>(b, 0)) + " B";
}
static QString fmtPct(double v) { return num(v, 1) + "%"; }

// ----------------------------------------------------------------------------
// Dados
// ----------------------------------------------------------------------------
struct Prog {
    QString pkg, name, desc, version, iconPath;
    qint64 bytes = 0;
    QPixmap pix;
};
struct BigFile {
    qint64 size = 0;
    QString path;
};
struct ScanOut {
    qint64 personal = 0, games = 0, downloads = 0, other = 0;
    std::vector<BigFile> big;
};

// Varredura: soma o espaco REAL ocupado (blocos alocados), sem seguir links simbolicos nem sair do disco.
struct Walker {
    ScanOut *out;
    qint64 minBytes;
    dev_t dev = 0;
    bool account = true;
    std::string dl, trash;
    std::set<std::string> games;

    void addBig(qint64 sz, const std::string &path)
    {
        BigFile f;
        f.size = sz;
        f.path = QString::fromLocal8Bit(path.c_str());
        out->big.push_back(f);
        if (out->big.size() > 800) {
            std::sort(out->big.begin(), out->big.end(), [](const BigFile &a, const BigFile &b) { return a.size > b.size; });
            out->big.resize(400);
        }
    }

    // bucket: 0 pessoal, 1 jogos, 2 downloads, 3 outros
    void walk(const std::string &dir, int bucket, bool top)
    {
        if (gCancel.load())
            return;
        DIR *d = opendir(dir.c_str());
        if (!d)
            return;
        while (dirent *e = readdir(d)) {
            if (gCancel.load())
                break;
            const char *n = e->d_name;
            if (n[0] == '.' && (n[1] == 0 || (n[1] == '.' && n[2] == 0)))
                continue;
            const std::string path = dir + "/" + n;
            struct stat st;
            if (lstat(path.c_str(), &st) != 0)
                continue;
            if (S_ISLNK(st.st_mode))
                continue;
            if (S_ISDIR(st.st_mode)) {
                if (st.st_dev != dev)
                    continue;
                int b = bucket;
                if (account) {
                    if (top && n[0] == '.')
                        b = 3;
                    if (games.count(path))
                        b = 1;
                    else if (!dl.empty() && path == dl)
                        b = 2;
                    else if (path == trash)
                        b = 3;
                }
                walk(path, b, false);
            } else if (S_ISREG(st.st_mode)) {
                qint64 sz = qint64(st.st_blocks) * 512;
                if (sz <= 0)
                    sz = st.st_size;
                if (account) {
                    switch (bucket) {
                    case 1: out->games += sz; break;
                    case 2: out->downloads += sz; break;
                    case 3: out->other += sz; break;
                    default: out->personal += sz; break;
                    }
                }
                if (sz >= minBytes && bucket != 1 && path.rfind(trash, 0) != 0)
                    addBig(sz, path);
            }
        }
        closedir(d);
    }
};

static void scanJob(ScanOut &out, const QString &home, const QString &downloads, qint64 minBytes, bool whole)
{
    const std::string h = home.toLocal8Bit().toStdString();
    struct stat hs;
    Walker w;
    w.out = &out;
    w.minBytes = minBytes;
    w.dev = (stat(h.c_str(), &hs) == 0) ? hs.st_dev : 0;
    w.dl = downloads.toLocal8Bit().toStdString();
    w.trash = h + "/.local/share/Trash";
    for (const char *g : {"/.steam", "/.local/share/Steam", "/.wine", "/.var/app", "/Games", "/.local/share/lutris",
                          "/.local/share/umu", "/.local/share/Heroic", "/.config/heroic"})
        w.games.insert(h + g);
    w.walk(h, 0, true);
    if (whole && !gCancel.load()) {
        w.account = false;
        for (const char *r : {"/var", "/opt", "/usr", "/srv", "/root", "/tmp"}) {
            struct stat rs;
            if (stat(r, &rs) != 0)
                continue;
            w.dev = rs.st_dev;
            w.walk(r, 0, false);
        }
    }
    std::sort(out.big.begin(), out.big.end(), [](const BigFile &a, const BigFile &b) { return a.size > b.size; });
    if (out.big.size() > 300)
        out.big.resize(300);
}

static qint64 dirBytes(const QString &path)
{
    ScanOut o;
    Walker w;
    w.out = &o;
    w.minBytes = std::numeric_limits<qint64>::max();
    w.account = true;
    struct stat st;
    const std::string p = path.toLocal8Bit().toStdString();
    if (lstat(p.c_str(), &st) != 0 || !S_ISDIR(st.st_mode))
        return 0;
    w.dev = st.st_dev;
    w.trash = "/nunca";
    w.walk(p, 0, false);
    return o.personal + o.games + o.downloads + o.other;
}

// Roda um programa sem congelar a janela (processa eventos enquanto espera).
static bool runProc(const QString &prog, const QStringList &args, QByteArray *out, QString *err, int timeoutMs, int *code = nullptr)
{
    QProcess pr;
    pr.start(prog, args);
    if (!pr.waitForStarted(5000)) {
        if (err) *err = QStringLiteral("nao consegui iniciar %1").arg(prog);
        if (code) *code = 127;
        return false;
    }
    QElapsedTimer t;
    t.start();
    while (pr.state() != QProcess::NotRunning) {
        pr.waitForFinished(40);
        QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, 20);
        if (t.elapsed() > timeoutMs) {
            pr.kill();
            pr.waitForFinished(2000);
            if (err) *err = QStringLiteral("tempo esgotado");
            if (code) *code = 124;
            return false;
        }
    }
    if (out) *out = pr.readAllStandardOutput();
    const int c = pr.exitStatus() == QProcess::NormalExit ? pr.exitCode() : 1;
    if (code) *code = c;
    if (c != 0 && err) *err = QString::fromUtf8(pr.readAllStandardError()).trimmed();
    return c == 0;
}

// ----------------------------------------------------------------------------
// Desenho: helpers (mesma ideia do original em GDI+)
// ----------------------------------------------------------------------------
static QColor Col(int r, int g, int b, int a = 255) { return QColor(r, g, b, a); }
static const QColor BGD(14, 3, 7); // "furo" escuro dos icones
static const double PI_F = 3.14159265;

static QStringList families() { return {"Noto Sans", "Segoe UI", "Cantarell", "DejaVu Sans", "Sans Serif"}; }
static QFont F(double px, bool bold = false)
{
    QFont f;
    f.setFamilies(families());
    f.setPixelSize(qMax(6, int(px + 0.5)));
    f.setWeight(bold ? QFont::Bold : QFont::Normal);
    return f;
}

static QPainterPath rrPath(double x, double y, double w, double h, double r)
{
    QPainterPath p;
    p.addRoundedRect(QRectF(x, y, w, h), r, r);
    return p;
}
static void fillRR(QPainter &p, const QBrush &b, double x, double y, double w, double h, double r) { p.fillPath(rrPath(x, y, w, h, r), b); }
static void strokeRR(QPainter &p, const QPen &pen, double x, double y, double w, double h, double r)
{
    p.save();
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    p.drawPath(rrPath(x, y, w, h, r));
    p.restore();
}
static void fr(QPainter &p, const QColor &c, double x, double y, double w, double h) { p.fillRect(QRectF(x, y, w, h), c); }
static void fe(QPainter &p, const QBrush &b, double x, double y, double w, double h)
{
    p.save();
    p.setPen(Qt::NoPen);
    p.setBrush(b);
    p.drawEllipse(QRectF(x, y, w, h));
    p.restore();
}
static void fpoly(QPainter &p, const QBrush &b, const QVector<QPointF> &pts)
{
    p.save();
    p.setPen(Qt::NoPen);
    p.setBrush(b);
    p.drawPolygon(pts.constData(), int(pts.size()));
    p.restore();
}
static void fpie(QPainter &p, const QBrush &b, double x, double y, double w, double h, double startCw, double sweepCw)
{
    p.save();
    p.setPen(Qt::NoPen);
    p.setBrush(b);
    p.drawPie(QRectF(x, y, w, h), int(-startCw * 16), int(-sweepCw * 16));
    p.restore();
}
static QPen PN(const QColor &c, double w, Qt::PenCapStyle cap = Qt::FlatCap)
{
    QPen p(c, w);
    p.setCapStyle(cap);
    p.setJoinStyle(Qt::RoundJoin);
    return p;
}
static void ln(QPainter &p, const QPen &pen, double x1, double y1, double x2, double y2)
{
    p.save();
    p.setPen(pen);
    p.drawLine(QPointF(x1, y1), QPointF(x2, y2));
    p.restore();
}
static void lines(QPainter &p, const QPen &pen, const QVector<QPointF> &pts)
{
    p.save();
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    p.drawPolyline(pts.constData(), int(pts.size()));
    p.restore();
}

// texto: cy = centro vertical; align 0=esq, 1=centro, 2=dir; maxW>0 corta com "..."
static void Txt(QPainter &p, const QString &s, double x, double cy, double size, const QColor &col, int align = 0,
                bool bold = false, double maxW = 0, bool shrink = false)
{
    QFont f = F(size, bold);
    QString t = s;
    if (maxW > 0) {
        const double w = QFontMetricsF(f).horizontalAdvance(s);
        if (shrink && w > maxW) {
            f = F(size * maxW / w, bold);
            t = s;
        } else {
            t = QFontMetricsF(f).elidedText(s, Qt::ElideRight, maxW);
        }
    }
    const double L = 1200.0;
    const double rx = (align == 0) ? x : (align == 1) ? x - L / 2 : x - L;
    const int fl = (align == 0 ? Qt::AlignLeft : align == 1 ? Qt::AlignHCenter : Qt::AlignRight) | Qt::AlignVCenter | Qt::TextSingleLine;
    p.save();
    p.setFont(f);
    p.setPen(col);
    p.drawText(QRectF(rx, cy - 40.0, L, 80.0), fl, t);
    p.restore();
}

static void Card(QPainter &p, double x, double y, double w, double h, double r = 16.0)
{
    const QPainterPath pa = rrPath(x, y, w, h, r);
    QLinearGradient br(x, y, x, y + h);
    br.setColorAt(0, Col(50, 6, 14));
    br.setColorAt(1, Col(24, 4, 9));
    p.fillPath(pa, br);
    p.save();
    p.setPen(PN(Col(120, 20, 40), 1.6));
    p.setBrush(Qt::NoBrush);
    p.drawPath(pa);
    p.restore();
}
static void Divider(QPainter &p, double x1, double x2, double y) { ln(p, PN(Col(110, 18, 36), 1.4), x1, y, x2, y); }

static void Arrow(QPainter &p, double cx, double cy, const QColor &c)
{
    const QPen pen = PN(c, 2.2, Qt::RoundCap);
    ln(p, pen, cx - 8, cy, cx + 8, cy);
    ln(p, pen, cx + 2, cy - 6, cx + 8, cy);
    ln(p, pen, cx + 2, cy + 6, cx + 8, cy);
}
static void LinkRight(QPainter &p, const QString &s, double xRight, double cy, double size = 19.0, bool hot = false)
{
    const QColor c = hot ? Col(255, 110, 130) : Col(230, 56, 82);
    Txt(p, s, xRight - 24.0, cy, size, c, 2);
    Arrow(p, xRight - 8.0, cy, c);
}

// logo "C" estilizado
static void Logo(QPainter &p, double x, double y, double w, double h, int alpha = 255)
{
    QPainterPath pa;
    pa.moveTo(98, 0);
    pa.cubicTo(40, -6, -4, 24, 8, 62);
    pa.cubicTo(16, 92, 58, 98, 96, 80);
    pa.cubicTo(80, 66, 70, 66, 62, 68);
    pa.cubicTo(40, 72, 30, 56, 34, 42);
    pa.cubicTo(40, 24, 62, 22, 98, 22);
    pa.closeSubpath();
    QTransform m;
    m.translate(x, y);
    m.scale(w / 100.0, h / 100.0);
    pa = m.map(pa);
    QLinearGradient br(x, y, x + w, y + h);
    br.setColorAt(0, Col(255, 70, 90, alpha));
    br.setColorAt(1, Col(130, 6, 24, alpha));
    p.fillPath(pa, br);
    p.save();
    p.setPen(PN(Col(255, 120, 130, alpha / 2), 1.2));
    p.setBrush(Qt::NoBrush);
    p.drawPath(pa);
    p.restore();
}

// ----------------------------------------------------------------------------
// Icones
// ----------------------------------------------------------------------------
static void IcoBars(QPainter &g, double cx, double cy, const QColor &c)
{
    fr(g, c, cx - 14, cy - 2, 8, 16);
    fr(g, c, cx - 4, cy - 14, 8, 28);
    fr(g, c, cx + 6, cy - 7, 8, 21);
}
static void IcoFolder(QPainter &g, double cx, double cy, const QColor &c)
{
    fillRR(g, c, cx - 15, cy - 13, 15, 9, 2);
    fillRR(g, c, cx - 15, cy - 8, 30, 22, 3);
}
static void IcoTrash(QPainter &g, double cx, double cy, const QColor &c)
{
    fillRR(g, c, cx - 5, cy - 16, 10, 5, 1.5);
    fr(g, c, cx - 13, cy - 12, 26, 4);
    fillRR(g, c, cx - 10, cy - 6, 20, 21, 3);
    const QPen p = PN(BGD, 2.2);
    ln(g, p, cx - 4, cy - 1, cx - 4, cy + 10);
    ln(g, p, cx + 4, cy - 1, cx + 4, cy + 10);
}
static void IcoGear(QPainter &g, double cx, double cy, const QColor &c)
{
    g.save();
    g.translate(cx, cy);
    for (int i = 0; i < 8; i++) {
        fr(g, c, -3.5, -16, 7, 8);
        g.rotate(45.0);
    }
    g.setPen(PN(c, 7));
    g.setBrush(Qt::NoBrush);
    g.drawEllipse(QRectF(-8, -8, 16, 16));
    g.restore();
}
static void IcoInfo(QPainter &g, double cx, double cy, const QColor &c)
{
    fe(g, c, cx - 13, cy - 13, 26, 26);
    fe(g, BGD, cx - 2.2, cy - 8, 4.4, 4.4);
    fr(g, BGD, cx - 2.2, cy - 2, 4.4, 10);
}
static void IcoPerson(QPainter &g, double cx, double cy, const QColor &c)
{
    fe(g, c, cx - 7.5, cy - 15, 15, 15);
    fpie(g, c, cx - 13, cy + 1, 26, 26, 180, 180);
}
static void IcoGamepad(QPainter &g, double cx, double cy, const QColor &c)
{
    fillRR(g, c, cx - 19, cy - 10, 38, 22, 10);
    fillRR(g, c, cx - 18, cy + 2, 11, 12, 5);
    fillRR(g, c, cx + 7, cy + 2, 11, 12, 5);
    fr(g, BGD, cx - 11, cy - 4, 8, 2.6);
    fr(g, BGD, cx - 8.3, cy - 6.8, 2.6, 8);
    fe(g, BGD, cx + 6, cy - 6, 4, 4);
    fe(g, BGD, cx + 11, cy - 2, 4, 4);
}
static void IcoDownload(QPainter &g, double cx, double cy, const QColor &c)
{
    fr(g, c, cx - 2.5, cy - 15, 5, 14);
    fpoly(g, c, {QPointF(cx - 10, cy - 3), QPointF(cx + 10, cy - 3), QPointF(cx, cy + 8)});
    lines(g, PN(c, 3), {QPointF(cx - 14, cy + 3), QPointF(cx - 14, cy + 13), QPointF(cx + 14, cy + 13), QPointF(cx + 14, cy + 3)});
}
static void IcoDots(QPainter &g, double cx, double cy, const QColor &c)
{
    for (int i = -1; i <= 1; i++)
        fe(g, c, cx + i * 15 - 3.5, cy - 3.5, 7, 7);
}
static void IcoHdd(QPainter &g, double cx, double cy, const QColor &c)
{
    fillRR(g, c, cx - 16, cy - 16, 32, 14, 4);
    fillRR(g, c, cx - 16, cy + 1, 32, 15, 4);
    fe(g, BGD, cx + 7, cy + 6, 5, 5);
    fr(g, BGD, cx - 10, cy - 10, 12, 3);
}
static void IcoLayers(QPainter &g, double cx, double cy, const QColor &c)
{
    fpoly(g, c, {QPointF(cx, cy - 15), QPointF(cx + 17, cy - 7), QPointF(cx, cy + 1), QPointF(cx - 17, cy - 7)});
    lines(g, PN(c, 3), {QPointF(cx - 16, cy + 2), QPointF(cx, cy + 10), QPointF(cx + 16, cy + 2)});
    lines(g, PN(c, 3), {QPointF(cx - 16, cy + 9), QPointF(cx, cy + 17), QPointF(cx + 16, cy + 9)});
}
static void IcoPie(QPainter &g, double cx, double cy, const QColor &c)
{
    fpie(g, c, cx - 15, cy - 13, 30, 30, 0, 285);
    fpie(g, c, cx - 12, cy - 17, 30, 30, 285, 75);
}
static void IcoStar(QPainter &g, double cx, double cy, const QColor &c, double R = 15.0)
{
    QVector<QPointF> pts;
    for (int i = 0; i < 10; i++) {
        const double a = -PI_F / 2 + i * PI_F / 5;
        const double r = (i % 2 == 0) ? R : R * 0.45;
        pts.push_back(QPointF(cx + std::cos(a) * r, cy + std::sin(a) * r));
    }
    fpoly(g, c, pts);
}
static void IcoBolt(QPainter &g, double cx, double cy, const QColor &c)
{
    fpoly(g, c, {QPointF(cx + 4, cy - 15), QPointF(cx - 10, cy + 3), QPointF(cx - 1, cy + 3), QPointF(cx - 5, cy + 16),
                 QPointF(cx + 10, cy - 3), QPointF(cx + 1, cy - 3)});
}
static void IcoBroom(QPainter &g, double cx, double cy, const QColor &c)
{
    ln(g, PN(c, 3, Qt::RoundCap), cx + 12, cy - 14, cx + 1, cy - 1);
    fpoly(g, c, {QPointF(cx - 2, cy - 3), QPointF(cx + 5, cy + 1), QPointF(cx + 1, cy + 12), QPointF(cx - 13, cy + 14), QPointF(cx - 9, cy + 4)});
    const QPen d = PN(BGD, 1.6);
    ln(g, d, cx - 8, cy + 6, cx - 6, cy + 13);
    ln(g, d, cx - 3, cy + 5, cx - 2, cy + 12);
}
static void IcoGearSmall(QPainter &g, double cx, double cy, const QColor &c) { IcoGear(g, cx, cy, c); }

// icones de arquivos (documentos)
static void Doc(QPainter &g, double cx, double cy, const QColor &body) { fillRR(g, body, cx - 12, cy - 14, 24, 28, 3); }
static void IcoRar(QPainter &g, double cx, double cy)
{
    const QColor cs[6] = {Col(200, 40, 50), Col(60, 90, 200), Col(230, 190, 40), Col(60, 160, 70), Col(150, 60, 170), Col(210, 120, 40)};
    for (int i = 0; i < 6; i++)
        fr(g, cs[i], cx - 13 + (i % 2) * 13.0, cy - 14 + (i / 2) * 9.5, 13, 9.5);
    fr(g, Col(235, 200, 150), cx - 5, cy - 6, 10, 12);
}
static void IcoMkv(QPainter &g, double cx, double cy)
{
    Doc(g, cx, cy, Col(170, 70, 190));
    fr(g, Qt::white, cx - 6, cy + 1, 3, 7);
    fr(g, Qt::white, cx - 1.5, cy - 3, 3, 11);
    fr(g, Qt::white, cx + 3, cy, 3, 8);
}
static void IcoZip(QPainter &g, double cx, double cy)
{
    Doc(g, cx, cy, Col(240, 180, 40));
    const QColor d(120, 70, 10);
    for (int i = 0; i < 4; i++)
        fr(g, d, cx - 2 + (i % 2) * 2.5, cy - 12 + i * 4.0, 2.5, 2.5);
    fr(g, d, cx - 4, cy + 5, 8, 6);
}
static void IcoIso(QPainter &g, double cx, double cy)
{
    Doc(g, cx, cy, Col(236, 240, 250));
    fe(g, Col(40, 100, 220), cx - 8, cy - 5, 16, 16);
    fe(g, Col(236, 240, 250), cx - 2.5, cy + 0.5, 5, 5);
}
static void IcoMp4(QPainter &g, double cx, double cy)
{
    Doc(g, cx, cy, Col(50, 130, 230));
    fillRR(g, Qt::white, cx - 8, cy - 6, 16, 14, 2);
    fpoly(g, Col(50, 130, 230), {QPointF(cx - 3, cy - 3), QPointF(cx - 3, cy + 5), QPointF(cx + 4, cy + 1)});
}
static void IcoGeneric(QPainter &g, double cx, double cy, const QString &ext)
{
    Doc(g, cx, cy, Col(120, 124, 140));
    fr(g, Col(160, 164, 180), cx + 3, cy - 14, 9, 9);
    Txt(g, ext.left(4).toUpper(), cx, cy + 6, 8.5, Qt::white, 1, true);
}
static void IcoFile(QPainter &g, double cx, double cy, const QString &path)
{
    const QString e = QFileInfo(path).suffix().toLower();
    if (e == "rar" || e == "7z")
        IcoRar(g, cx, cy);
    else if (e == "zip" || e == "tar" || e == "gz" || e == "xz" || e == "zst" || e == "bz2" || e == "tgz" || e == "deb")
        IcoZip(g, cx, cy);
    else if (e == "mkv" || e == "avi" || e == "mov" || e == "webm")
        IcoMkv(g, cx, cy);
    else if (e == "mp4" || e == "m4v")
        IcoMp4(g, cx, cy);
    else if (e == "iso" || e == "img")
        IcoIso(g, cx, cy);
    else
        IcoGeneric(g, cx, cy, e.isEmpty() ? QStringLiteral("ARQ") : e);
}

// ----------------------------------------------------------------------------
// Janela
// ----------------------------------------------------------------------------
enum Page { P_OVERVIEW = 0, P_FILES = 1, P_PROGS = 2, P_SETTINGS = 3 };
enum {
    H_NAV = 100, H_CLEAN = 200, H_MIN = 210, H_MAX = 211, H_CLOSE = 212, H_L_DETAILS = 220, H_L_PROGS = 221,
    H_L_FILES = 222, H_RESCAN = 230, H_CHIP_SIZE = 300, H_CHIP_SCOPE = 320, H_PROG = 1000, H_FILE = 3000, H_TRASH = 5000
};
static const int kSizesMB[5] = {50, 100, 250, 500, 1024};

struct Hit {
    QRectF r;
    int id;
};

class DiskWindow : public QWidget
{
public:
    DiskWindow()
    {
        setWindowFlags(Qt::FramelessWindowHint | Qt::Window);
        setAttribute(Qt::WA_TranslucentBackground);
        setMouseTracking(true);
        setWindowTitle("Cisma Disk");
        setMinimumSize(768, 512);
        resize(1152, 768);
        const QRect g = QGuiApplication::primaryScreen()->availableGeometry();
        move(g.center() - QPoint(width() / 2, height() / 2));

        home = QDir::homePath();
        downloads = QStandardPaths::writableLocation(QStandardPaths::DownloadLocation);
        QSettings s(home + "/.config/cisma-os/disk.conf", QSettings::IniFormat);
        minIdx = qBound(0, s.value("min_idx", 1).toInt(), 4);
        whole = s.value("whole_disk", false).toBool();

        toastTimer.setSingleShot(true);
        connect(&toastTimer, &QTimer::timeout, [this] { toast.clear(); update(); });

        refreshDisk();
        loadProgs();
        startScan();
    }
    ~DiskWindow() override
    {
        gCancel = true;
        if (scanThr) {
            scanThr->wait();
        }
    }

    // --- usado por --grab ---
    bool ready() const { return !scanning && progsLoaded; }
    void setPage(int p) { page = qBound(0, p, 3); }

protected:
    // --------------------------- estado ---------------------------
    QString home, downloads;
    qint64 dTotal = 0, dFree = 0;
    ScanOut scan;
    bool scanning = false, scanned = false, progsLoaded = false, busy = false;
    std::vector<Prog> progs;
    int page = P_OVERVIEW, hover = -1;
    int minIdx = 1;
    bool whole = false;
    int scroll[4] = {0, 0, 0, 0};
    QVector<Hit> hits;
    QString toast;
    QTimer toastTimer;
    bool big = false;
    QThread *scanThr = nullptr;
    QProcess *listProc = nullptr;
    int scanGen = 0;

    qint64 minBytes() const { return qint64(kSizesMB[minIdx]) * 1024 * 1024; }
    qint64 dUsed() const { return qMax<qint64>(0, dTotal - dFree); }
    qint64 appsBytes() const
    {
        qint64 t = 0;
        for (const Prog &p : progs)
            t += p.bytes;
        return t;
    }

    struct Cat {
        QString name;
        qint64 bytes;
        int icon;
    };
    std::vector<Cat> cats() const
    {
        const qint64 used = dUsed();
        const qint64 games = scan.games + appsBytes();
        const qint64 sum = scan.personal + games + scan.downloads + scan.other;
        const qint64 sys = qMax<qint64>(0, used - sum);
        std::vector<Cat> c = {{"Arquivos Pessoais", scan.personal, 0},
                              {"Jogos e Aplicativos", games, 1},
                              {"Arquivos do Sistema", sys, 2},
                              {"Downloads", scan.downloads, 3},
                              {"Outros", scan.other, 4}};
        std::stable_sort(c.begin(), c.end(), [](const Cat &a, const Cat &b) {
            if (a.icon == 4 || b.icon == 4)
                return b.icon == 4 && a.icon != 4;
            return a.bytes > b.bytes;
        });
        return c;
    }

    std::vector<int> progOrder() const
    {
        std::vector<int> o(progs.size());
        for (size_t i = 0; i < o.size(); i++)
            o[i] = int(i);
        std::stable_sort(o.begin(), o.end(), [this](int a, int b) { return progs[a].bytes > progs[b].bytes; });
        return o;
    }

    // --------------------------- dados ---------------------------
    void refreshDisk()
    {
        QStorageInfo si(QStringLiteral("/"));
        si.refresh();
        dTotal = si.bytesTotal();
        dFree = si.bytesFree();
    }

    void startScan()
    {
        if (scanThr) {
            gCancel = true;
            scanThr->wait();
            gCancel = false;
        }
        const int gen = ++scanGen;
        scanning = true;
        refreshDisk();
        auto res = std::make_shared<ScanOut>();
        const QString h = home, dl = downloads;
        const qint64 mn = minBytes();
        const bool wh = whole;
        QThread *t = QThread::create([res, h, dl, mn, wh] { scanJob(*res, h, dl, mn, wh); });
        scanThr = t;
        connect(t, &QThread::finished, this, [this, t, res, gen] {
            if (scanThr == t)
                scanThr = nullptr;
            t->deleteLater();
            if (gen != scanGen)
                return;
            scan = *res;
            scanning = false;
            scanned = true;
            update();
        });
        t->start();
        update();
    }

    void loadProgs()
    {
        if (listProc)
            return;
        listProc = new QProcess(this);
        connect(listProc, &QProcess::finished, this, [this] {
            const QByteArray out = listProc->readAllStandardOutput();
            listProc->deleteLater();
            listProc = nullptr;
            progs.clear();
            const QJsonArray arr = QJsonDocument::fromJson(out).object().value("apps").toArray();
            for (const QJsonValue &v : arr) {
                const QJsonObject o = v.toObject();
                Prog p;
                p.pkg = o.value("pkg").toString();
                if (p.pkg.isEmpty())
                    continue;
                p.name = o.value("name").toString();
                p.desc = o.value("desc").toString();
                p.version = o.value("version").toString();
                p.iconPath = o.value("iconpath").toString();
                p.bytes = qint64(o.value("size_kb").toDouble()) * 1024;
                if (!p.iconPath.isEmpty())
                    p.pix = QPixmap(p.iconPath);
                progs.push_back(p);
            }
            progsLoaded = true;
            update();
        });
        connect(listProc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError) {
            if (listProc && listProc->state() == QProcess::NotRunning) {
                listProc->deleteLater();
                listProc = nullptr;
                progsLoaded = true;
                update();
            }
        });
        listProc->start("/usr/bin/python3", QStringList{"-I", libDir() + "/cisma_uninstall.py", "list"});
    }

    void say(const QString &t, int ms = 5000)
    {
        toast = t;
        toastTimer.start(ms);
        update();
    }

    // --------------------------- dialogos ---------------------------
    bool ask(const QString &title, const QString &text, const QString &okText)
    {
        QMessageBox m(this);
        m.setWindowTitle(title);
        m.setIcon(QMessageBox::Question);
        m.setText(text);
        QPushButton *ok = m.addButton(okText, QMessageBox::AcceptRole);
        m.addButton("Cancelar", QMessageBox::RejectRole);
        m.setDefaultButton(nullptr);
        style(m);
        m.exec();
        return m.clickedButton() == static_cast<QAbstractButton *>(ok);
    }
    void info(const QString &title, const QString &text, bool warn = false)
    {
        QMessageBox m(this);
        m.setWindowTitle(title);
        m.setIcon(warn ? QMessageBox::Warning : QMessageBox::Information);
        m.setText(text);
        m.addButton("OK", QMessageBox::AcceptRole);
        style(m);
        m.exec();
    }
    static void style(QWidget &w)
    {
        w.setStyleSheet("QMessageBox{background:#1a0509;} QLabel{color:#f4e8ea;font-size:14px;}"
                        "QPushButton{background:#4a0814;color:#fff;border:1px solid #c81a38;border-radius:6px;padding:7px 18px;min-width:90px;}"
                        "QPushButton:hover{background:#96122a;}");
    }

    // --------------------------- acoes ---------------------------
    void trashFile(const BigFile &f)
    {
        const QString name = QFileInfo(f.path).fileName();
        if (!ask("Mover para a lixeira", QString("Mover \"%1\" (%2) para a lixeira?\n\n%3").arg(name, fmtSize(f.size), f.path), "Mover para a lixeira"))
            return;
        if (gDryRun) {
            say("Simulacao: nada foi movido.");
            return;
        }
        if (!QFile::moveToTrash(f.path)) {
            info("Nao deu", "Nao consegui mover para a lixeira (sem permissao ou o arquivo ja sumiu).", true);
            return;
        }
        scan.big.erase(std::remove_if(scan.big.begin(), scan.big.end(), [&](const BigFile &b) { return b.path == f.path; }), scan.big.end());
        say(QString("%1 na lixeira. Esvazie a lixeira para liberar o espaco.").arg(fmtSize(f.size)));
        startScan();
    }

    void fileMenu(const BigFile &f, const QPoint &gpos)
    {
        QMenu m(this);
        m.setStyleSheet("QMenu{background:#1a0509;color:#f4e8ea;border:1px solid #78142a;padding:4px;}"
                        "QMenu::item{padding:7px 22px;} QMenu::item:selected{background:#96122a;}");
        QAction *aShow = m.addAction("Mostrar na pasta");
        QAction *aOpen = m.addAction("Abrir");
        QAction *aCopy = m.addAction("Copiar caminho");
        m.addSeparator();
        QAction *aTrash = m.addAction("Mover para a lixeira");
        QAction *r = m.exec(gpos);
        if (r == aShow)
            QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(f.path).absolutePath()));
        else if (r == aOpen)
            QDesktopServices::openUrl(QUrl::fromLocalFile(f.path));
        else if (r == aCopy)
            QGuiApplication::clipboard()->setText(f.path);
        else if (r == aTrash)
            trashFile(f);
    }

    void uninstall(const Prog &pr)
    {
        if (busy)
            return;
        busy = true;
        QApplication::setOverrideCursor(Qt::BusyCursor);
        say("Verificando o que sai junto...", 60000);
        QByteArray out;
        QString err;
        const bool okPlan = runProc("/usr/bin/python3", {"-I", libDir() + "/cisma_uninstall.py", "plan", pr.pkg}, &out, &err, 130000);
        QApplication::restoreOverrideCursor();
        toast.clear();
        busy = false;
        const QJsonObject o = QJsonDocument::fromJson(out).object();
        if (!okPlan || !o.value("ok").toBool()) {
            const QString why = o.value("error").toString().isEmpty() ? err : o.value("error").toString();
            info("Nao posso remover", QString("%1 nao pode ser removido agora.\n\n%2").arg(pr.name, why), true);
            update();
            return;
        }
        QString extra;
        for (const QJsonValue &v : o.value("extra").toArray())
            extra += (extra.isEmpty() ? "" : ", ") + v.toString();
        QString msg = QString("Desinstalar %1 (%2)?").arg(pr.name, fmtSize(pr.bytes));
        if (!extra.isEmpty())
            msg += "\n\nTambem vao sair junto: " + extra + ".";
        if (!ask("Desinstalar", msg, "Desinstalar"))
            return;
        if (gDryRun) {
            say("Simulacao: nada foi removido.");
            return;
        }
        busy = true;
        QApplication::setOverrideCursor(Qt::BusyCursor);
        say("Desinstalando... (pode pedir a senha)", 600000);
        int code = 0;
        QString e2;
        const bool ok = runProc("pkexec", {libDir() + "/apt-helper", "remove", pr.pkg}, nullptr, &e2, 1800000, &code);
        QApplication::restoreOverrideCursor();
        toast.clear();
        busy = false;
        if (ok) {
            say(QString("%1 desinstalado. %2 liberados.").arg(pr.name, fmtSize(pr.bytes)));
            progsLoaded = false;
            loadProgs();
            refreshDisk();
            startScan();
        } else if (code == 126 || code == 127) {
            say("Cancelado.");
        } else if (code == 3) {
            info("Recusado", "Remover isso quebraria o sistema.\n" + e2, true);
        } else {
            info("Falhou", "Nao consegui desinstalar.\n\n" + e2.left(600), true);
        }
        update();
    }

    struct Target {
        QString label;
        QStringList paths;
        qint64 bytes = 0;
    };
    QVector<Target> tempTargets() const
    {
        Target thumbs{"Miniaturas", {home + "/.cache/thumbnails"}, 0};
        // So pastas de cache CONHECIDAS e seguras (lista fechada). Nunca varre ~/.cache inteiro: audio, Bluetooth,
        // portais e outros servicos guardam estado la, e apagar isso pode fazer dispositivos sumirem.
        Target cache{"Cache de navegadores e pip", {}, 0};
        for (const char *d : {"mozilla", "chromium", "google-chrome", "BraveSoftware", "microsoft-edge", "pip"}) {
            const QString p = home + "/.cache/" + d;
            if (QFileInfo(p).isDir())
                cache.paths << p;
        }
        Target trash{"Lixeira", {}, 0};
        for (const char *sub : {"/.local/share/Trash/files", "/.local/share/Trash/info"})
            for (const QFileInfo &fi : QDir(home + sub).entryInfoList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System | QDir::Hidden))
                trash.paths << fi.absoluteFilePath();
        return {thumbs, cache, trash};
    }
    static qint64 pathBytes(const QString &p)
    {
        struct stat st;
        const QByteArray b = p.toLocal8Bit();
        if (lstat(b.constData(), &st) != 0)
            return 0;
        if (S_ISDIR(st.st_mode))
            return dirBytes(p);
        const qint64 sz = qint64(st.st_blocks) * 512;
        return sz > 0 ? sz : qint64(st.st_size);
    }
    static void removePath(const QString &p)
    {
        struct stat st;
        const QByteArray b = p.toLocal8Bit();
        if (lstat(b.constData(), &st) != 0)
            return;
        if (S_ISDIR(st.st_mode))
            QDir(p).removeRecursively();
        else
            QFile::remove(p);
    }

    void cleanTemp()
    {
        if (busy)
            return;
        busy = true;
        say("Calculando o que pode ser limpo...", 600000);
        QApplication::setOverrideCursor(Qt::BusyCursor);
        auto targets = std::make_shared<QVector<Target>>(tempTargets());
        QThread *t = QThread::create([targets] {
            for (Target &tg : *targets)
                for (const QString &p : tg.paths)
                    tg.bytes += pathBytes(p);
        });
        QEventLoop loop;
        connect(t, &QThread::finished, &loop, &QEventLoop::quit);
        t->start();
        loop.exec(QEventLoop::ExcludeUserInputEvents);
        t->deleteLater();
        QApplication::restoreOverrideCursor();
        toast.clear();
        busy = false;

        qint64 total = 0;
        QString lines;
        for (const Target &tg : *targets) {
            total += tg.bytes;
            lines += QString("\n  - %1: %2").arg(tg.label, fmtSize(tg.bytes));
        }
        if (total < 1024 * 1024) {
            say("Nada relevante para limpar. Ja esta tudo em ordem!");
            return;
        }
        if (!ask("Limpar arquivos temporarios",
                 QString("Posso liberar %1 (so arquivos do seu usuario):%2\n\nFeche os navegadores antes: o cache deles sera recriado depois. Continuar?")
                     .arg(fmtSize(total), lines),
                 "Limpar"))
            return;
        if (gDryRun) {
            say("Simulacao: nada foi apagado.");
            return;
        }
        busy = true;
        say("Limpando...", 600000);
        QApplication::setOverrideCursor(Qt::BusyCursor);
        QThread *t2 = QThread::create([targets] {
            for (const Target &tg : *targets)
                for (const QString &p : tg.paths)
                    removePath(p);
        });
        QEventLoop loop2;
        connect(t2, &QThread::finished, &loop2, &QEventLoop::quit);
        t2->start();
        loop2.exec(QEventLoop::ExcludeUserInputEvents);
        t2->deleteLater();
        QApplication::restoreOverrideCursor();
        busy = false;
        say(QString("Pronto! %1 liberados.").arg(fmtSize(total)));
        refreshDisk();
        startScan();
    }

    void saveSettings()
    {
        QDir().mkpath(home + "/.config/cisma-os");
        QSettings s(home + "/.config/cisma-os/disk.conf", QSettings::IniFormat);
        s.setValue("min_idx", minIdx);
        s.setValue("whole_disk", whole);
    }

    // --------------------------- hit-test ---------------------------
    QPointF logical(const QPoint &p) const { return QPointF(p.x() * W0 / qMax(1, width()), p.y() * H0 / qMax(1, height())); }
    int hitAt(const QPointF &l) const
    {
        for (int i = hits.size() - 1; i >= 0; --i)
            if (hits[i].r.contains(l))
                return hits[i].id;
        return -1;
    }
    void addHit(const QRectF &r, int id) { hits.push_back({r, id}); }

    int maxScroll() const
    {
        int rows = 0;
        if (page == P_FILES)
            rows = int(scan.big.size());
        else if (page == P_PROGS)
            rows = int(progs.size());
        return qMax(0, rows * 58 - 780);
    }

    void toggleSize()
    {
        const QRect wa = QGuiApplication::primaryScreen()->availableGeometry();
        int nw, nh;
        if (!big) {
            nw = wa.width() - 20;
            nh = int(nw / 1.5);
            if (nh > wa.height() - 20) {
                nh = wa.height() - 20;
                nw = int(nh * 1.5);
            }
        } else {
            nw = 1152;
            nh = 768;
        }
        big = !big;
        setGeometry(wa.left() + (wa.width() - nw) / 2, wa.top() + (wa.height() - nh) / 2, nw, nh);
    }

    // --------------------------- eventos ---------------------------
    void keyPressEvent(QKeyEvent *e) override
    {
        if (e->key() == Qt::Key_Escape)
            close();
        else if (e->key() == Qt::Key_F5)
            startScan();
        else
            QWidget::keyPressEvent(e);
    }
    void wheelEvent(QWheelEvent *e) override
    {
        if (page != P_FILES && page != P_PROGS)
            return;
        scroll[page] = qBound(0, scroll[page] - (e->angleDelta().y() > 0 ? 58 : -58), maxScroll());
        update();
    }
    void mouseMoveEvent(QMouseEvent *e) override
    {
        const int id = hitAt(logical(e->pos()));
        if (id != hover) {
            hover = id;
            setCursor(id >= 0 ? Qt::PointingHandCursor : Qt::ArrowCursor);
            update();
        }
    }
    void leaveEvent(QEvent *) override
    {
        if (hover != -1) {
            hover = -1;
            update();
        }
    }
    void mouseDoubleClickEvent(QMouseEvent *e) override
    {
        const QPointF l = logical(e->pos());
        if (hitAt(l) < 0 && l.y() < 85 && l.x() > 252 && l.x() < 1320)
            toggleSize();
    }
    void mousePressEvent(QMouseEvent *e) override
    {
        if (e->button() != Qt::LeftButton || busy)
            return;
        const QPointF l = logical(e->pos());
        const int id = hitAt(l);
        if (id < 0) {
            if ((l.y() < 85 && l.x() > 252 && l.x() < 1320) || (l.x() < 252 && l.y() < 150))
                if (windowHandle())
                    windowHandle()->startSystemMove();
            return;
        }
        const std::vector<int> order = progOrder();
        if (id >= H_NAV && id < H_NAV + 4) {
            page = id - H_NAV;
        } else if (id == H_MIN) {
            showMinimized();
        } else if (id == H_MAX) {
            toggleSize();
        } else if (id == H_CLOSE) {
            close();
        } else if (id == H_L_DETAILS || id == H_L_FILES) {
            page = P_FILES;
        } else if (id == H_L_PROGS) {
            page = P_PROGS;
        } else if (id == H_CLEAN) {
            cleanTemp();
        } else if (id == H_RESCAN) {
            startScan();
        } else if (id >= H_CHIP_SIZE && id < H_CHIP_SIZE + 5) {
            minIdx = id - H_CHIP_SIZE;
            saveSettings();
            startScan();
        } else if (id >= H_CHIP_SCOPE && id < H_CHIP_SCOPE + 2) {
            whole = (id == H_CHIP_SCOPE + 1);
            saveSettings();
            startScan();
        } else if (id >= H_PROG && id < H_PROG + 5000) {
            const size_t k = size_t(id - H_PROG);
            if (k < order.size())
                uninstall(progs[size_t(order[k])]);
        } else if (id >= H_TRASH && id < H_TRASH + 5000) {
            const size_t k = size_t(id - H_TRASH);
            if (k < scan.big.size())
                trashFile(scan.big[k]);
        } else if (id >= H_FILE && id < H_FILE + 2000) {
            const size_t k = size_t(id - H_FILE);
            if (k < scan.big.size())
                fileMenu(scan.big[k], e->globalPosition().toPoint());
        }
        hover = -1;
        update();
    }
    void closeEvent(QCloseEvent *e) override
    {
        gCancel = true;
        e->accept();
        QApplication::quit();
    }

    // --------------------------- desenho ---------------------------
    void paintEvent(QPaintEvent *) override
    {
        hits.clear();
        QPainter g(this);
        g.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing | QPainter::SmoothPixmapTransform);
        g.scale(width() / W0, height() / H0);
        g.setClipPath(rrPath(0, 0, W0, H0, 22));

        const QColor cMain = Col(244, 232, 234), cMuted = Col(214, 184, 190), cRed = Col(224, 24, 52);
        drawBackground(g);
        drawSidebar(g, cMain, cMuted);
        drawTop(g, cMuted);

        switch (page) {
        case P_OVERVIEW: drawOverview(g, cMain, cMuted, cRed); break;
        case P_FILES: drawFilesPage(g, cMain, cMuted, cRed); break;
        case P_PROGS: drawProgsPage(g, cMain, cMuted, cRed); break;
        default: drawSettings(g, cMain, cMuted, cRed); break;
        }
        drawToast(g);
    }

    void drawBackground(QPainter &g)
    {
        QLinearGradient bg(0, 0, 0, H0);
        bg.setColorAt(0, Col(30, 4, 9));
        bg.setColorAt(1, Col(12, 2, 6));
        g.fillRect(QRectF(0, 0, W0, H0), bg);
        fr(g, Col(8, 2, 4, 150), 0, 0, 252, H0);
        auto glow = [&](double x, double y, double w, double h, int a) {
            g.save();
            g.translate(x + w / 2, y + h / 2);
            g.scale(1.0, h / w);
            QRadialGradient rg(0, 0, w / 2);
            rg.setColorAt(0, Col(150, 12, 36, a));
            rg.setColorAt(1, Col(150, 12, 36, 0));
            g.setPen(Qt::NoPen);
            g.setBrush(rg);
            g.drawEllipse(QRectF(-w / 2, -w / 2, w, w));
            g.restore();
        };
        glow(-160, 640, 560, 480, 95);
        glow(700, -220, 900, 360, 55);
        strokeRR(g, PN(Col(120, 14, 34), 3), 1.5, 1.5, W0 - 3, H0 - 3, 22);
        ln(g, PN(Col(150, 20, 42), 2), 252.5, 10, 252.5, 1014);
    }

    void drawSidebar(QPainter &g, const QColor &cMain, const QColor &cMuted)
    {
        Logo(g, 80, 36, 100, 88);
        const QString navTxt[4] = {"Vis\u00e3o Geral", "Arquivos Pesados", "Desinstalar Programas", "Configura\u00e7\u00f5es"};
        const double navY[4] = {195, 265, 330, 395};
        for (int i = 0; i < 4; i++) {
            const bool sel = (i == page);
            const bool hov = (hover == H_NAV + i);
            addHit(QRectF(10, navY[i] - 33, 242, 66), H_NAV + i);
            if (sel) {
                const QPainterPath pa = rrPath(10, navY[i] - 33, 242, 66, 8);
                QLinearGradient br(10, 0, 252, 0);
                br.setColorAt(0, Col(190, 18, 44));
                br.setColorAt(1, Col(70, 8, 20));
                g.fillPath(pa, br);
                strokeRR(g, PN(Col(220, 40, 66, 120), 1.2), 10, navY[i] - 33, 242, 66, 8);
            } else if (hov) {
                fillRR(g, Col(160, 16, 40, 60), 10, navY[i] - 33, 242, 66, 8);
            }
            const QColor ic = sel ? Col(255, 255, 255) : Col(236, 150, 160);
            const QColor tc = sel ? Col(255, 255, 255) : cMuted;
            switch (i) {
            case 0: IcoBars(g, 50, navY[i], ic); break;
            case 1: IcoFolder(g, 50, navY[i], ic); break;
            case 2: IcoTrash(g, 50, navY[i], ic); break;
            default: IcoGear(g, 50, navY[i], ic); break;
            }
            // tamanho unico; se o rotulo nao couber ao lado do icone, quebra em duas linhas (nunca encolhe nem corta)
            const double nw = QFontMetricsF(F(20)).horizontalAdvance(navTxt[i]);
            const int sp = navTxt[i].lastIndexOf(' ');
            if (nw > 162.0 && sp > 0) {
                Txt(g, navTxt[i].left(sp), 86, navY[i] - 12, 20, tc, 0);
                Txt(g, navTxt[i].mid(sp + 1), 86, navY[i] + 12, 20, tc, 0);
            } else {
                Txt(g, navTxt[i], 86, navY[i], 20, tc, 0);
            }
        }
        Card(g, 23, 775, 216, 225, 14);
        IcoInfo(g, 52, 804, Col(244, 150, 160));
        Txt(g, "Cisma Disk", 84, 803, 20, cMain, 0);
        Txt(g, QString("v") + kVersion, 84, 826, 15, cMuted, 0);
        Divider(g, 24, 238, 850);
        Txt(g, "Menos peso.", 131, 882, 15.5, Col(240, 40, 66), 1);
        Txt(g, "Mais controle.", 131, 903, 15.5, Col(240, 40, 66), 1);
        Logo(g, 100, 930, 58, 54, 235);
    }

    void drawTop(QPainter &g, const QColor &cMuted)
    {
        const QString sub[4] = {"Libere espa\u00e7o. Tenha mais performance.", "Os maiores arquivos do seu computador.",
                                "Programas ordenados pelo espa\u00e7o que ocupam.", "Ajuste como o Cisma Disk analisa o disco."};
        const QString ttl[4] = {"Cisma Disk", "Arquivos Pesados", "Desinstalar Programas", "Configura\u00e7\u00f5es"};
        Txt(g, ttl[page], 266, 42, 33, Qt::white, 0);
        Txt(g, sub[page], 267, 73, 18, cMuted, 0);

        addHit(QRectF(1322, 11, 52, 52), H_MIN);
        addHit(QRectF(1395, 11, 52, 52), H_MAX);
        addHit(QRectF(1468, 11, 52, 52), H_CLOSE);
        ln(g, PN(hover == H_MIN ? Qt::white : Col(236, 226, 228), 2.4), 1338, 37, 1358, 37);
        g.save();
        g.setPen(PN(hover == H_MAX ? Qt::white : Col(236, 226, 228), 2.4));
        g.setBrush(Qt::NoBrush);
        g.drawRect(QRectF(1412, 27, 19, 17));
        g.restore();
        const QPen cp = PN(hover == H_CLOSE ? Col(255, 90, 110) : Col(235, 28, 56), 3, Qt::RoundCap);
        ln(g, cp, 1486, 27, 1502, 43);
        ln(g, cp, 1502, 27, 1486, 43);
    }

    void drawToast(QPainter &g)
    {
        if (toast.isEmpty())
            return;
        const QFont f = F(18);
        const double w = qMin(760.0, QFontMetricsF(f).horizontalAdvance(toast) + 60);
        const double x = 790 - w / 2 + 120;
        fillRR(g, Col(20, 3, 8, 240), x, 54, w, 44, 22);
        strokeRR(g, PN(Col(224, 32, 64), 1.6), x, 54, w, 44, 22);
        Txt(g, toast, x + w / 2, 76, 18, Qt::white, 1, false, w - 30);
    }

    // ---------- pagina: visao geral ----------
    void drawOverview(QPainter &g, const QColor &cMain, const QColor &cMuted, const QColor &cRed)
    {
        const qint64 used = dUsed();
        const double pct = dTotal > 0 ? double(used) / double(dTotal) : 0.0;

        // CARD 1: espaco
        Card(g, 266, 106, 1251, 241, 16);
        {
            const double cx = 437, cy = 225;
            g.save();
            g.setBrush(Qt::NoBrush);
            g.setPen(PN(Col(104, 14, 30), 28));
            g.drawEllipse(QRectF(cx - 86, cy - 86, 172, 172));
            g.setPen(PN(Col(214, 16, 48), 28));
            g.drawArc(QRectF(cx - 86, cy - 86, 172, 172), 90 * 16, -int(360.0 * pct * 16.0));
            g.restore();
            fe(g, Col(22, 3, 8), cx - 72, cy - 72, 144, 144);
            g.save();
            g.setPen(PN(Col(70, 10, 24), 1.5));
            g.setBrush(Qt::NoBrush);
            g.drawEllipse(QRectF(cx - 72, cy - 72, 144, 144));
            g.restore();
            Txt(g, fmtPct(pct * 100.0), cx, 221, 36, Col(250, 238, 240), 1, true);
            Txt(g, "do disco", cx, 256, 21, cMuted, 1);
        }
        Txt(g, "Espa\u00e7o utilizado", 618, 164, 26, cMuted, 0);
        Txt(g, fmtSize(used, 1), 612, 219, 68, Col(250, 238, 240), 0, true);
        Txt(g, QString("de %1").arg(fmtSize(dTotal, 1)), 618, 272, 25, cMuted, 0);
        fillRR(g, Col(92, 12, 26), 617, 297, 458, 12, 6);
        {
            QLinearGradient f(617, 0, 990, 0);
            f.setColorAt(0, Col(232, 20, 54));
            f.setColorAt(1, Col(200, 12, 42));
            fillRR(g, f, 617, 297, qMax(12.0, 458.0 * pct), 12, 6);
        }
        ln(g, PN(Col(120, 20, 40), 1.6), 1138, 133, 1138, 322);
        {
            const QColor ic = Col(238, 40, 70);
            IcoHdd(g, 1195, 173, ic);
            IcoLayers(g, 1195, 225, ic);
            IcoPie(g, 1195, 276, ic);
            Txt(g, "Disco principal (/)", 1241, 173, 24, cMain, 0);
            Txt(g, QString("%1 livres").arg(fmtSize(dFree, 1)), 1241, 225, 24, cMain, 0);
            Txt(g, QString("%1 ocupado").arg(fmtPct(pct * 100.0)), 1241, 276, 24, cMain, 0);
        }

        // CARD 2: onde mais pesa
        Card(g, 266, 368, 619, 329, 16);
        IcoBars(g, 301, 399, cRed);
        Txt(g, "Onde mais pesa?", 327, 399, 23, cMain, 0);
        if (scanning)
            Txt(g, "Analisando...", 640, 399, 17, cMuted, 0);
        addHit(QRectF(708, 380, 170, 38), H_L_DETAILS);
        LinkRight(g, "Ver detalhes", 858, 399, 19, hover == H_L_DETAILS);
        Divider(g, 268, 883, 424);
        {
            const std::vector<Cat> cs = cats();
            const double lblY[5] = {449, 502, 554, 606, 659};
            const double barY[5] = {470, 522, 575, 627, 679};
            const double valY[5] = {456, 509, 561, 613, 665};
            for (size_t k = 0; k < cs.size() && k < 5; k++) {
                const Cat &c = cs[k];
                const QColor ic = Col(236, 150, 160);
                switch (c.icon) {
                case 0: IcoPerson(g, 312, valY[k] - 4, ic); break;
                case 1: IcoGamepad(g, 312, valY[k], ic); break;
                case 2: IcoGearSmall(g, 312, valY[k], ic); break;
                case 3: IcoDownload(g, 312, valY[k], ic); break;
                default: IcoDots(g, 312, valY[k] + 8, ic); break;
                }
                const double share = used > 0 ? double(c.bytes) / double(used) : 0.0;
                Txt(g, c.name, 358, lblY[k], 18.5, cMain, 0);
                fillRR(g, Col(92, 12, 26), 358, barY[k] - 6, 275, 12, 6);
                const double fw = (!scanned && c.icon != 2) ? 0.0 : qBound(0.0, 275.0 * share * 1.0, 275.0);
                if (fw > 1) {
                    QLinearGradient f(358, 0, 358 + fw, 0);
                    f.setColorAt(0, Col(236, 24, 58));
                    f.setColorAt(1, Col(206, 14, 44));
                    fillRR(g, f, 358, barY[k] - 6, qMax(12.0, fw), 12, 6);
                }
                const bool known = scanned || c.icon == 2;
                Txt(g, known ? fmtSize(c.bytes, 1) : QString("..."), 743, valY[k], 23, cMain, 2);
                Txt(g, known ? fmtPct(share * 100.0) : QString(""), 850, valY[k] + 1, 19, cMuted, 2);
            }
        }

        // CARD 3: programas que mais pesam
        Card(g, 904, 368, 613, 329, 16);
        IcoTrash(g, 940, 400, cRed);
        Txt(g, "Programas que mais pesam", 968, 399, 23, cMain, 0);
        addHit(QRectF(1342, 380, 160, 38), H_L_PROGS);
        LinkRight(g, "Ver todos", 1492, 399, 19, hover == H_L_PROGS);
        Divider(g, 906, 1515, 424);
        {
            const std::vector<int> order = progOrder();
            if (order.empty())
                Txt(g, progsLoaded ? "Nenhum programa encontrado." : "Carregando programas...", 1210, 540, 20, cMuted, 1);
            for (size_t i = 0; i < order.size() && i < 5; i++)
                drawProgRow(g, order[i], int(i), 456 + 51.0 * double(i), 954, 1001, 1322, cMain, cMuted, false);
        }

        // CARD 4: arquivos grandes
        Card(g, 266, 717, 772, 267, 16);
        IcoStar(g, 301, 748, cRed, 15);
        Txt(g, "Arquivos Grandes Encontrados", 329, 748, 23, cMain, 0);
        addHit(QRectF(878, 730, 160, 36), H_L_FILES);
        LinkRight(g, "Ver todos", 1018, 748, 17, hover == H_L_FILES);
        Divider(g, 268, 1036, 771);
        {
            if (scan.big.empty())
                Txt(g, scanning ? "Procurando arquivos grandes..." : QString("Nenhum arquivo acima de %1 MB.").arg(kSizesMB[minIdx]), 652, 878, 19, cMuted, 1);
            for (size_t i = 0; i < scan.big.size() && i < 5; i++) {
                const BigFile &f = scan.big[i];
                const double y = 794 + 36.0 * double(i);
                addHit(QRectF(274, y - 18, 756, 36), H_FILE + int(i));
                if (hover == H_FILE + int(i))
                    fillRR(g, Col(160, 16, 40, 50), 274, y - 18, 756, 36, 8);
                IcoFile(g, 311, y, f.path);
                Txt(g, QFileInfo(f.path).fileName(), 354, y, 16.5, cMain, 0, false, 240);
                Txt(g, shortDir(f.path), 603, y, 16, cMuted, 0, false, 300);
                Txt(g, fmtSize(f.size), 1008, y, 17.5, cMain, 2);
            }
        }

        // CARD 5: dica + limpeza
        Card(g, 1058, 717, 459, 275, 16);
        Logo(g, 1365, 770, 122, 122, 110);
        IcoBolt(g, 1104, 751, cRed);
        Txt(g, "Dica do Cisma Disk", 1141, 751, 26, Col(228, 28, 56), 0);
        Txt(g, "Desinstale programas que voc\u00ea", 1078, 799, 19.5, cMain, 0);
        Txt(g, "n\u00e3o usa mais e limpe a pasta", 1078, 824, 19.5, cMain, 0);
        Txt(g, "Downloads para liberar ainda", 1078, 849, 19.5, cMain, 0);
        Txt(g, "mais espa\u00e7o!", 1078, 874, 19.5, cMain, 0);
        {
            const bool hov = (hover == H_CLEAN);
            addHit(QRectF(1078, 911, 417, 60), H_CLEAN);
            QLinearGradient br(0, 911, 0, 971);
            br.setColorAt(0, hov ? Col(190, 24, 54) : Col(150, 14, 38));
            br.setColorAt(1, hov ? Col(110, 10, 30) : Col(84, 8, 22));
            g.fillPath(rrPath(1078, 911, 417, 60, 10), br);
            strokeRR(g, PN(Col(224, 32, 64), 1.6), 1078, 911, 417, 60, 10);
            IcoBroom(g, 1118, 942, Qt::white);
            Txt(g, "Limpar Arquivos Tempor\u00e1rios", 1150, 942, 19, Qt::white, 0, false, 330, true);
        }
    }

    // "4:24.2.7-0ubuntu0.24.04" -> "24.2.7"
    static QString shortVersion(QString v)
    {
        const int c = v.indexOf(':');
        if (c >= 0)
            v = v.mid(c + 1);
        const int d = v.indexOf('-');
        if (d > 0)
            v = v.left(d);
        const int t = v.indexOf('+');
        if (t > 0)
            v = v.left(t);
        return v.left(18);
    }

    static QString shortDir(const QString &path)
    {
        QString d = QFileInfo(path).absolutePath() + "/";
        const QString h = QDir::homePath();
        if (d.startsWith(h))
            d = "~" + d.mid(h.size());
        return d;
    }

    // linha de programa (visao geral e pagina completa). xIcon = centro do icone, xName, xSize = borda direita do tamanho
    void drawProgRow(QPainter &g, int progIdx, int rank, double y, double xIcon, double xName, double xSize, const QColor &cMain,
                     const QColor &cMuted, bool twoLines)
    {
        const Prog &p = progs[size_t(progIdx)];
        if (!p.pix.isNull())
            g.drawPixmap(QRectF(xIcon - 21, y - 21, 42, 42), p.pix, QRectF(p.pix.rect()));
        else {
            fillRR(g, Col(140, 20, 44), xIcon - 21, y - 21, 42, 42, 10);
            Txt(g, p.name.left(1).toUpper(), xIcon, y, 22, Qt::white, 1, true);
        }
        if (twoLines) {
            Txt(g, p.name, xName, y - 10, 19.5, cMain, 0, false, 520);
            Txt(g, QString("%1  %2").arg(shortVersion(p.version), p.desc), xName, y + 14, 14.5, cMuted, 0, false, 760);
        } else {
            Txt(g, p.name, xName, y, 20, cMain, 0, false, 300);
        }
        Txt(g, fmtSize(p.bytes), xSize, y, 20, cMain, 2);
        const int id = H_PROG + rank;
        const double bx = twoLines ? 1370 : 1370;
        addHit(QRectF(bx, y - 20, 125, 40), id);
        const bool hov = (hover == id);
        fillRR(g, hov ? Col(150, 18, 42) : Col(74, 8, 20), bx, y - 20, 125, 40, 6);
        strokeRR(g, PN(hov ? Col(255, 70, 96) : Col(200, 26, 56), 1.6), bx, y - 20, 125, 40, 6);
        Txt(g, "Desinstalar", bx + 62.5, y, 18, hov ? Qt::white : Col(255, 74, 98), 1);
    }

    void listHeader(QPainter &g, const QString &title, int icon, const QString &count, const QColor &cMain, const QColor &cMuted, const QColor &cRed)
    {
        Card(g, 266, 106, 1251, 878, 16);
        if (icon == 0)
            IcoStar(g, 301, 140, cRed, 15);
        else
            IcoTrash(g, 301, 141, cRed);
        Txt(g, title, 329, 140, 24, cMain, 0);
        Txt(g, count, 1495, 140, 18, cMuted, 2);
        Divider(g, 268, 1515, 170);
    }

    // ---------- pagina: arquivos pesados ----------
    void drawFilesPage(QPainter &g, const QColor &cMain, const QColor &cMuted, const QColor &cRed)
    {
        QString cnt = scanning ? "Analisando..." : QString("%1 arquivo(s) acima de %2 MB").arg(scan.big.size()).arg(kSizesMB[minIdx]);
        listHeader(g, "Maiores arquivos", 0, cnt, cMain, cMuted, cRed);
        if (scan.big.empty()) {
            Txt(g, scanning ? "Procurando arquivos grandes..." : "Nenhum arquivo encontrado. Baixe o limite em Configura\u00e7\u00f5es.", 891, 540, 21, cMuted, 1);
            return;
        }
        g.save();
        g.setClipRect(QRectF(268, 172, 1247, 810));
        for (size_t i = 0; i < scan.big.size(); i++) {
            const double y = 205.0 + 58.0 * double(i) - scroll[P_FILES];
            if (y < 150 || y > 1010)
                continue;
            const BigFile &f = scan.big[i];
            const int rid = H_FILE + int(i);
            addHit(QRectF(280, y - 27, 1223, 54), rid);
            if (hover == rid || hover == H_TRASH + int(i))
                fillRR(g, Col(160, 16, 40, 45), 280, y - 27, 1223, 54, 8);
            IcoFile(g, 322, y, f.path);
            Txt(g, QFileInfo(f.path).fileName(), 366, y - 10, 19.5, cMain, 0, false, 720);
            Txt(g, shortDir(f.path), 366, y + 14, 14.5, cMuted, 0, false, 900);
            Txt(g, fmtSize(f.size), 1332, y, 20, cMain, 2);
            const int id = H_TRASH + int(i);
            addHit(QRectF(1370, y - 20, 125, 40), id);
            const bool hov = (hover == id);
            fillRR(g, hov ? Col(150, 18, 42) : Col(74, 8, 20), 1370, y - 20, 125, 40, 6);
            strokeRR(g, PN(hov ? Col(255, 70, 96) : Col(200, 26, 56), 1.6), 1370, y - 20, 125, 40, 6);
            Txt(g, "Lixeira", 1432.5, y, 18, hov ? Qt::white : Col(255, 74, 98), 1);
        }
        g.restore();
    }

    // ---------- pagina: programas ----------
    void drawProgsPage(QPainter &g, const QColor &cMain, const QColor &cMuted, const QColor &cRed)
    {
        const std::vector<int> order = progOrder();
        listHeader(g, "Programas instalados", 1, progsLoaded ? QString("%1 programa(s) \u2022 %2").arg(order.size()).arg(fmtSize(appsBytes())) : "Carregando...",
                   cMain, cMuted, cRed);
        if (order.empty()) {
            Txt(g, progsLoaded ? "Nenhum programa encontrado." : "Carregando programas...", 891, 540, 21, cMuted, 1);
            return;
        }
        g.save();
        g.setClipRect(QRectF(268, 172, 1247, 810));
        for (size_t i = 0; i < order.size(); i++) {
            const double y = 205.0 + 58.0 * double(i) - scroll[P_PROGS];
            if (y < 150 || y > 1010)
                continue;
            if (hover == H_PROG + int(i))
                fillRR(g, Col(160, 16, 40, 45), 280, y - 27, 1223, 54, 8);
            drawProgRow(g, order[i], int(i), y, 322, 366, 1332, cMain, cMuted, true);
        }
        g.restore();
    }

    // ---------- pagina: configuracoes ----------
    void chip(QPainter &g, const QString &label, double x, double y, double w, bool sel, int id)
    {
        addHit(QRectF(x, y, w, 52), id);
        const bool hov = hover == id;
        if (sel) {
            QLinearGradient br(0, y, 0, y + 52);
            br.setColorAt(0, Col(200, 20, 48));
            br.setColorAt(1, Col(120, 10, 30));
            g.fillPath(rrPath(x, y, w, 52, 10), br);
        } else {
            fillRR(g, hov ? Col(110, 14, 34) : Col(60, 8, 18), x, y, w, 52, 10);
        }
        strokeRR(g, PN(sel ? Col(255, 70, 96) : Col(150, 20, 42), 1.6), x, y, w, 52, 10);
        Txt(g, label, x + w / 2, y + 26, 19, sel ? Qt::white : Col(230, 200, 206), 1);
    }
    void drawSettings(QPainter &g, const QColor &cMain, const QColor &cMuted, const QColor &cRed)
    {
        Card(g, 266, 106, 1251, 878, 16);
        IcoGear(g, 301, 140, cRed);
        Txt(g, "An\u00e1lise", 329, 140, 24, cMain, 0);
        Divider(g, 268, 1515, 170);

        Txt(g, "Tamanho m\u00ednimo para um arquivo contar como grande", 306, 224, 21, cMain, 0);
        const QString sl[5] = {"50 MB", "100 MB", "250 MB", "500 MB", "1 GB"};
        for (int i = 0; i < 5; i++)
            chip(g, sl[i], 306 + 190.0 * i, 254, 170, i == minIdx, H_CHIP_SIZE + i);

        Txt(g, "Onde procurar", 306, 376, 21, cMain, 0);
        chip(g, "S\u00f3 minha pasta pessoal", 306, 406, 330, !whole, H_CHIP_SCOPE);
        chip(g, "Pasta pessoal + sistema (/var, /opt, /usr...)", 656, 406, 520, whole, H_CHIP_SCOPE + 1);

        Divider(g, 268, 1515, 506);
        const bool hov = hover == H_RESCAN;
        addHit(QRectF(306, 540, 360, 60), H_RESCAN);
        QLinearGradient br(0, 540, 0, 600);
        br.setColorAt(0, hov ? Col(190, 24, 54) : Col(150, 14, 38));
        br.setColorAt(1, hov ? Col(110, 10, 30) : Col(84, 8, 22));
        g.fillPath(rrPath(306, 540, 360, 60, 10), br);
        strokeRR(g, PN(Col(224, 32, 64), 1.6), 306, 540, 360, 60, 10);
        Txt(g, scanning ? "Analisando..." : "Analisar novamente", 486, 570, 19, Qt::white, 1);

        Txt(g, "O Cisma Disk s\u00f3 l\u00ea o disco. Apagar sempre pede confirma\u00e7\u00e3o: arquivos v\u00e3o para a lixeira e programas", 306, 660, 17.5, cMuted, 0);
        Txt(g, "saem pelo mesmo desinstalador protegido do sistema (que recusa o que quebraria o Cisma OS).", 306, 687, 17.5, cMuted, 0);
        Txt(g, "Arquivos de jogos (Steam, Wine, Lutris) ficam fora da lista de arquivos grandes: desinstale-os pelo launcher.", 306, 724, 17.5, cMuted, 0);
        Txt(g, "A limpeza de tempor\u00e1rios mexe s\u00f3 no seu usu\u00e1rio: miniaturas, cache de navegadores (e pip) e lixeira.", 306, 761, 17.5, cMuted, 0);
        Txt(g, "Atalho: F5 reanalisa \u2022 Esc fecha.", 306, 806, 17.5, cMuted, 0);
    }
};

// ----------------------------------------------------------------------------
static int selftest()
{
    int bad = 0;
    auto chk = [&](bool ok, const char *what) {
        if (!ok) {
            fprintf(stderr, "FALHOU: %s\n", what);
            bad++;
        }
    };
    chk(fmtSize(qint64(4.3 * 1024 * 1024 * 1024)) == "4,30 GB", "GB 2 casas");
    chk(fmtSize(qint64(470.3 * 1024.0 * 1024 * 1024), 1) == "470,3 GB", "GB 1 casa");
    chk(fmtSize(801LL * 1024 * 1024) == "801 MB", "MB inteiro");
    chk(fmtSize(2048) == "2 KB", "KB");
    chk(fmtPct(78.43) == "78,4%", "porcentagem");
    if (!bad)
        printf("OK: formatacoes (GB/MB/KB/%%)\n");

    // varredura: pessoal / downloads / jogos / ocultos, arquivos grandes, links simbolicos
    QTemporaryDir td;
    chk(td.isValid(), "pasta temporaria");
    if (td.isValid()) {
        const QString h = td.path();
        auto mk = [&](const QString &rel, int mb) {
            const QString f = h + "/" + rel;
            QDir().mkpath(QFileInfo(f).absolutePath());
            QFile fl(f);
            if (fl.open(QIODevice::WriteOnly)) {
                const QByteArray blk(1024 * 1024, 'x');
                for (int i = 0; i < mb; i++)
                    fl.write(blk);
            }
        };
        mk("Documents/a.bin", 3);
        mk("Downloads/b.iso", 4);
        mk(".steam/steamapps/game.bin", 5);
        mk(".local/share/Trash/files/lixo.bin", 2);
        mk(".cache/c.bin", 2);
        QFile::link(h + "/Documents/a.bin", h + "/Documents/link.bin");
        ScanOut o;
        gCancel = false;
        scanJob(o, h, h + "/Downloads", 1024 * 1024, false);
        const qint64 MB = 1024 * 1024;
        chk(o.personal >= 3 * MB && o.personal < 4 * MB, "pessoal conta so Documents (link ignorado)");
        chk(o.downloads >= 4 * MB && o.downloads < 5 * MB, "downloads");
        chk(o.games >= 5 * MB && o.games < 6 * MB, "jogos (.steam)");
        chk(o.other >= 4 * MB && o.other < 5 * MB, "outros (cache + lixeira)");
        bool hasGame = false, hasTrash = false, hasLink = false;
        for (const BigFile &b : o.big) {
            hasGame |= b.path.contains("/.steam/");
            hasTrash |= b.path.contains("/Trash/");
            hasLink |= b.path.endsWith("link.bin");
        }
        chk(!hasGame && !hasTrash && !hasLink, "arquivos grandes sem jogos, lixeira e links");
        chk(o.big.size() == 3 && o.big[0].path.endsWith("b.iso"), "grandes ordenados (b.iso, a.bin, c.bin)");
        chk(dirBytes(h + "/Downloads") >= 4 * MB, "dirBytes");
        if (!bad)
            printf("OK: varredura (categorias, grandes, links, jogos)\n");
    }
    return bad ? 1 : 0;
}

int main(int argc, char *argv[])
{
    // --version e --selftest nao precisam de tela
    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if (a == "--version") {
            printf("Cisma Disk %s\n", kVersion);
            return 0;
        }
        if (a == "--selftest")
            return selftest();
    }
    QApplication app(argc, argv);
    QGuiApplication::setApplicationName("cisma-disk");
    QGuiApplication::setDesktopFileName("cisma-disk");
    QString grab;
    int gpage = 0;
    for (int i = 1; i < argc; ++i) {
        const QString a = QString::fromLocal8Bit(argv[i]);
        if (a == "--dry-run")
            gDryRun = true;
        else if (a == "--grab" && i + 1 < argc)
            grab = QString::fromLocal8Bit(argv[++i]);
        else if (a == "--page" && i + 1 < argc)
            gpage = QString::fromLocal8Bit(argv[++i]).toInt();
    }
    DiskWindow w;
    w.setPage(gpage);
    w.show();
    QElapsedTimer waited;
    QTimer poll;
    if (!grab.isEmpty()) {
        waited.start();
        QObject::connect(&poll, &QTimer::timeout, [&] {
            if (w.ready() || waited.elapsed() > 20000) {
                poll.stop();
                QTimer::singleShot(200, [&] {
                    w.grab().save(grab);
                    QApplication::quit();
                });
            }
        });
        poll.start(100);
    }
    return app.exec();
}
