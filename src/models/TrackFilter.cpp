#include "TrackFilter.h"

TrackFilter::TrackFilter(const QString &keyword, const QSet<QString> &fmts)
    : formats(fmts), m_keyword(keyword.trimmed()),
      m_terms(m_keyword.simplified().split(QLatin1Char(' '), Qt::SkipEmptyParts)) {}

QString TrackFilter::summary() const {
    QStringList parts;
    if (!m_keyword.isEmpty()) parts << QStringLiteral("「%1」").arg(m_keyword);
    if (!formats.isEmpty()) {
        QStringList fs = QStringList(formats.constBegin(), formats.constEnd());
        fs.sort(Qt::CaseInsensitive);
        parts << fs.join(QLatin1Char('/'));
    }
    return parts.isEmpty() ? QStringLiteral("全部") : parts.join(QStringLiteral(" + "));
}

bool TrackFilter::matches(const Track &track) const {
    if (!formats.isEmpty() && !formats.contains(track.filterFormat())) return false;
    return matchesText(track);
}

bool TrackFilter::matchesText(const Track &track) const {
    if (m_terms.isEmpty()) return true;
    const QString title = track.title();
    QString fileName;
    // 次序有讲究：标题/艺术家最短最易命中，文件名要现取路径末段，放最后
    for (const QString &term : m_terms) {
        if (title.contains(term, Qt::CaseInsensitive) || track.artist().contains(term, Qt::CaseInsensitive) ||
            track.album().contains(term, Qt::CaseInsensitive))
            continue;
        if (fileName.isNull()) fileName = track.fileName();
        if (!fileName.contains(term, Qt::CaseInsensitive)) return false;
    }
    return true;
}

QList<int> TrackFilter::visibleRows(const QList<Track> &tracks) const {
    if (isEmpty()) return {};
    QList<int> rows;
    rows.reserve(tracks.size());
    for (int i = 0; i < tracks.size(); ++i)
        if (matches(tracks.at(i))) rows.append(i);
    return rows;
}

QStringList TrackFilter::formatOptions(const QList<Track> &tracks) {
    QSet<QString> seen;
    QStringList out;
    for (const Track &t : tracks) {
        const QString f = t.filterFormat();
        if (!seen.contains(f)) {
            seen.insert(f);
            out.append(f);
        }
    }
    out.sort(Qt::CaseInsensitive);
    return out;
}
