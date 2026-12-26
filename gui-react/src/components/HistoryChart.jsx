import React from "react";

/**
 * Formats a timestamp (seconds since the epoch) for a chart's time axis.
 *
 * A window of a few hours only needs the clock time; once the window spans more than about a
 * day and a half the day belongs in the label, or two points a day apart read as the same hour.
 */
export function formatChartTime(timestamp, spanSeconds) {
    const date = new Date(timestamp * 1000);
    const hours = String(date.getHours()).padStart(2, "0");
    const minutes = String(date.getMinutes()).padStart(2, "0");
    if (spanSeconds > 36 * 3600) {
        return `${date.getDate()}.${date.getMonth() + 1} ${hours}:${minutes}`;
    }
    return `${hours}:${minutes}`;
}

/**
 * A small line chart drawn in SVG, in the hand-drawn style of the rest of the dashboard.
 *
 * There is no charting library in this project, and adding one for six charts on one page would
 * be the largest dependency in the interface; the figures here are one polyline per series over
 * a shared time axis, which is all a history view needs. The axis is drawn to the data's own
 * extent, with zero included whenever the data never goes below it - a rate or a queue depth
 * read against a baseline that is not zero overstates the movement.
 *
 * @param {string} title    Chart caption.
 * @param {Array}  series   [{label, colour, points}], points being [timestamp, value] pairs,
 *                          oldest first. A series with no points is skipped; one point is drawn
 *                          as a dot rather than a line of zero length.
 * @param {Function} format Formats a value for the axis labels and the legend.
 * @param {?string} note   Small text under the chart, e.g. what the figures mean.
 */
export default function HistoryChart({title, series, format, note}) {
    const width = 600;
    const height = 150;
    const padLeft = 56;
    const padRight = 10;
    const padTop = 10;
    const padBottom = 22;
    const innerWidth = width - padLeft - padRight;
    const innerHeight = height - padTop - padBottom;

    const drawn = (series || []).filter(entry => entry.points && entry.points.length > 0);
    if (drawn.length === 0) {
        return <div style={{border: "1px solid #d8d8d8", borderRadius: "6px", padding: "10px 14px",
                            background: "#fcfcfc"}}>
            <div style={{fontWeight: "bold", marginBottom: "4px"}}>{title}</div>
            <div style={{color: "#888", fontSize: "0.85em"}}>No samples in this window.</div>
        </div>;
    }

    let tMin = Infinity;
    let tMax = -Infinity;
    let vMin = Infinity;
    let vMax = -Infinity;
    for (const entry of drawn) {
        for (const [t, v] of entry.points) {
            if (t < tMin) tMin = t;
            if (t > tMax) tMax = t;
            if (v < vMin) vMin = v;
            if (v > vMax) vMax = v;
        }
    }
    // A baseline of zero when nothing goes below it: rates, queues and counts all start at
    // nothing, and a chart that crops to the data's own range makes a small change look large.
    if (vMin >= 0) vMin = 0;
    if (vMax === vMin) vMax = vMin + 1;
    const span = tMax - tMin;

    const x = t => padLeft + (span > 0 ? (t - tMin) / span : 0.5) * innerWidth;
    const y = v => padTop + (1 - (v - vMin) / (vMax - vMin)) * innerHeight;

    const ticks = [vMax, (vMax + vMin) / 2, vMin];
    const timeLabels = span > 0
        ? [tMin, (tMin + tMax) / 2, tMax]
        : [tMin];

    const formatValue = format || (value => value);

    return <div style={{border: "1px solid #d8d8d8", borderRadius: "6px", padding: "10px 14px",
                        background: "#fcfcfc", flex: "1 1 380px", minWidth: "320px"}}>
        <div style={{fontWeight: "bold", marginBottom: "4px"}}>{title}</div>
        <svg viewBox={`0 0 ${width} ${height}`} style={{width: "100%", height: "auto", display: "block"}}
             role="img" aria-label={title}>
            {ticks.map((tick, index) => <g key={index}>
                <line x1={padLeft} x2={width - padRight} y1={y(tick)} y2={y(tick)}
                      stroke="#e4e4e4" strokeWidth="1"/>
                <text x={padLeft - 6} y={y(tick) + 4} textAnchor="end"
                      fontSize="10" fill="#888">{formatValue(tick)}</text>
            </g>)}
            {timeLabels.map((stamp, index) => <text key={index}
                      x={index === 0 ? padLeft : (index === timeLabels.length - 1 ? width - padRight : (padLeft + width - padRight) / 2)}
                      y={height - 6}
                      textAnchor={index === 0 ? "start" : (index === timeLabels.length - 1 ? "end" : "middle")}
                      fontSize="10" fill="#888">
                {formatChartTime(stamp, span)}
            </text>)}
            {drawn.map((entry, entryIndex) => {
                if (entry.points.length === 1) {
                    const [t, v] = entry.points[0];
                    return <circle key={entryIndex} cx={x(t)} cy={y(v)} r="2.5" fill={entry.colour}/>;
                }
                const path = entry.points.map(([t, v]) => `${x(t).toFixed(1)},${y(v).toFixed(1)}`).join(" ");
                return <polyline key={entryIndex} points={path} fill="none"
                                 stroke={entry.colour} strokeWidth="1.5"
                                 strokeLinejoin="round" strokeLinecap="round"/>;
            })}
        </svg>
        <div style={{display: "flex", flexWrap: "wrap", gap: "12px", marginTop: "4px", fontSize: "0.8em"}}>
            {drawn.map((entry, index) => <span key={index} style={{display: "inline-flex", alignItems: "center", gap: "4px"}}>
                <span style={{width: "10px", height: "10px", background: entry.colour,
                              borderRadius: "2px", display: "inline-block"}}/>
                <span style={{color: "#555"}}>{entry.label}</span>
            </span>)}
        </div>
        {note ? <div style={{color: "#888", fontSize: "0.82em", marginTop: "6px"}}>{note}</div> : null}
    </div>;
}