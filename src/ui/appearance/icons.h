#pragma once

#include <QColor>
#include <QIcon>
#include <QRectF>

class QPainter;

namespace phoneshrink::appearance {

// First 12 enum values & names are immutable for 0.17.0 backward compatibility.
enum class Glyph {
    // Original 12 glyphs
    Back,
    Search,
    Queue,
    More,
    Phone,
    Folder,
    Play,
    Image,
    Check,
    Warning,
    Copy,
    Refresh,

    // Navigation & window controls
    ChevronRight,
    ChevronDown,
    ChevronUp,
    ExternalLink,
    Minimize,
    Maximize,
    Restore,
    Close,

    // Media & files
    Video,
    FolderOpen,
    FileVideo,
    FileImage,
    Film,
    Sparkles,

    // Connection & device
    Usb,
    Cable,
    Unplug,
    PlugZap,

    // Playback & compare
    Pause,
    Square,
    ZoomIn,
    Columns2,
    Eye,
    Sliders,

    // Queue & actions
    ListChecks,
    History,
    HardDrive,
    Trash2,
    RotateCcw,
    Download,
    ArrowRightLeft,
    Plus,
    Filter,
    X,

    // Status & settings
    CheckCircle,
    AlertCircle,
    Info,
    ShieldCheck,
    Cpu,
    Settings,
    Sun,
    Moon,
    Monitor,

    // Extra UI utility glyphs
    FileText,
    Palette,
    Clock,
};

inline constexpr int kGlyphCount = 58;

// Scalable 24-unit Lucide vector glyphs compiled into C++ path tables (zero Qt6Svg dependency).
void paintGlyph(QPainter &painter, const QRectF &rect, Glyph glyph, const QColor &ink);
void paintGlyphDuotone(QPainter &painter, const QRectF &rect, Glyph glyph, const QColor &ink, const QColor &accentFill);

// Dynamic-color QIcons: when ink is invalid, repaints using active theme textPrimary / disabled / selection colors.
QIcon icon(Glyph glyph, const QColor &ink = {});
QIcon duotoneIcon(Glyph glyph, const QColor &ink = {}, const QColor &accentFill = {});
QIcon accentIcon(Glyph glyph);
QIcon mutedIcon(Glyph glyph);

} // namespace phoneshrink::appearance
