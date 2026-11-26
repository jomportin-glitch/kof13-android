package io.github.kof13recomp;

import android.content.Context;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import org.json.JSONArray;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Full-screen interactive Crimson Trial (Roguelike Mode) overlay for KOF XIII Global Match.
 * Supports smooth zero-lag Touch AND full Physical Gamepad navigation (D-Pad / L-Stick / A / B / X / Y / L / R).
 */
public final class CrimsonOverlay extends FrameLayout {
    // Modal kinds matching games/kof13/roguelike.h
    public static final int MODAL_NONE = 0;
    public static final int MODAL_STARTER = 1;
    public static final int MODAL_DRAFT = 2;
    public static final int MODAL_PATH = 3;
    public static final int MODAL_SHOP = 4;
    public static final int MODAL_SANCTUARY = 5;
    public static final int MODAL_EVENT = 6;
    public static final int MODAL_VICTORY = 7;
    public static final int MODAL_GAMEOVER = 8;
    public static final int MODAL_HUB = 9;
    public static final int MODAL_RESUME = 10;

    // UI action codes matching games/kof13/roguelike.h
    private static final int ACT_TOGGLE_ENABLED = 1;
    private static final int ACT_TOGGLE_COVENANT = 2;
    private static final int ACT_PICK_STARTER = 3;
    private static final int ACT_PICK_DRAFT = 4;
    private static final int ACT_REROLL_DRAFT = 5;
    private static final int ACT_SALVAGE_DRAFT = 6;
    private static final int ACT_PICK_PATH = 7;
    private static final int ACT_BUY_SHOP = 8;
    private static final int ACT_LEAVE_SHOP = 9;
    private static final int ACT_PICK_SANCTUARY = 10;
    private static final int ACT_PICK_EVENT = 11;
    private static final int ACT_BOSS_CONTINUE = 12;
    private static final int ACT_BUY_META = 13;
    private static final int ACT_CLOSE_MODAL = 14;
    private static final int ACT_ABANDON_RUN = 15;
    private static final int ACT_REROLL_SHOP = 16;
    private static final int ACT_SUSPEND_RUN = 17;
    private static final int ACT_RESUME_CHOICE = 18;

    private static final int COL_BG = 0xE80A0C12;
    private static final int COL_CARD = 0xFF141824;
    private static final int COL_CARD_HI = 0xFF1E2436;
    private static final int COL_CRIMSON = 0xFFE12D39;
    private static final int COL_GOLD = 0xFFF5B731;
    private static final int COL_CYAN = 0xFF38BDF8;
    private static final int COL_EMERALD = 0xFF34D399;
    private static final int COL_PURPLE = 0xFFA855F7;
    private static final int COL_CURSE = 0xFF991B1B;
    private static final int COL_TEXT = 0xFFF1F5F9;
    private static final int COL_MUTED = 0xFF94A3B8;

    public interface Host {
        String getRogueStateJson();
        boolean sendRogueAction(int action, int p1, int p2);
        void onCrimsonClosed(boolean wasHub);
    }

    private final Host host;
    private final boolean swapAbxy;
    private final float dp;
    private final Handler ui = new Handler(Looper.getMainLooper());

    private final LinearLayout rootSheet;
    private final TextView titleView;
    private final TextView bannerView;
    private final TextView statsStrip;
    private final ScrollView bodyScroll;
    private final LinearLayout bodyBox;
    private final LinearLayout footerBar;
    private final TextView padHintView;

    // Track navigable focus targets for crisp D-Pad / Stick / A / B control
    private static final class NavTarget {
        final View view;
        final Runnable onActivate;
        final Runnable onStyleUpdate;

        NavTarget(View v, Runnable act, Runnable style) {
            this.view = v;
            this.onActivate = act;
            this.onStyleUpdate = style;
        }
    }

    private static final class PendingChoice {
        final String badge;
        final int badgeColor;
        final String heading;
        final String desc;
        final String detail;
        final String confirmLabel;
        final int confirmColor;
        final JSONArray statChanges;
        final int action;
        final int p1;
        final int p2;

        PendingChoice(String badge, int badgeColor, String heading, String desc, String detail,
                      String confirmLabel, int confirmColor, JSONArray statChanges,
                      int action, int p1, int p2) {
            this.badge = badge;
            this.badgeColor = badgeColor;
            this.heading = heading;
            this.desc = desc;
            this.detail = detail;
            this.confirmLabel = confirmLabel;
            this.confirmColor = confirmColor;
            this.statChanges = statChanges;
            this.action = action;
            this.p1 = p1;
            this.p2 = p2;
        }
    }

    private final List<NavTarget> navTargets = new ArrayList<>();
    private int focusIdx = 0;
    private int currentModal = MODAL_NONE;
    private int prevModal = MODAL_NONE;
    private int hubTab = 0;  // 0 = Crimson Altar (Meta), 1 = Build/Buffs/Debuffs, 2 = Mode & Records
    private boolean inspectingBuild = false;
    private PendingChoice pendingConfirm = null;
    private int savedFocusBeforeConfirm = 0;
    private float prevAxisX = 0f, prevAxisY = 0f, prevHatX = 0f, prevHatY = 0f;
    private boolean closing = false;

    public CrimsonOverlay(Context ctx, Host host, boolean swapAbxy) {
        super(ctx);
        this.host = host;
        this.swapAbxy = swapAbxy;
        this.dp = ctx.getResources().getDisplayMetrics().density;

        setFocusable(true);
        setFocusableInTouchMode(true);
        setBackgroundColor(0xC805060A);

        rootSheet = new LinearLayout(ctx);
        rootSheet.setOrientation(LinearLayout.VERTICAL);
        rootSheet.setPadding(px(14), px(12), px(14), px(10));
        rootSheet.setBackground(pillBg(COL_BG, 0xFF3A1A22, px(14), px(2)));

        // Top Header Bar
        LinearLayout header = new LinearLayout(ctx);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);

        titleView = new TextView(ctx);
        titleView.setTextColor(COL_GOLD);
        titleView.setTextSize(17);
        titleView.setTypeface(Typeface.DEFAULT_BOLD);
        LinearLayout.LayoutParams tp = new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f);
        header.addView(titleView, tp);

        statsStrip = new TextView(ctx);
        statsStrip.setTextColor(COL_TEXT);
        statsStrip.setTextSize(12);
        statsStrip.setTypeface(Typeface.MONOSPACE);
        header.addView(statsStrip);
        rootSheet.addView(header);

        bannerView = new TextView(ctx);
        bannerView.setTextColor(0xFFE2E8F0);
        bannerView.setTextSize(13);
        bannerView.setPadding(0, px(4), 0, px(8));
        rootSheet.addView(bannerView);

        View divider = new View(ctx);
        divider.setBackgroundColor(0x44E12D39);
        rootSheet.addView(divider, new LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, px(1)));

        bodyScroll = new ScrollView(ctx);
        bodyScroll.setFillViewport(true);
        bodyScroll.setVerticalScrollBarEnabled(true);
        bodyBox = new LinearLayout(ctx);
        bodyBox.setOrientation(LinearLayout.VERTICAL);
        bodyBox.setPadding(0, px(8), 0, px(6));
        bodyScroll.addView(bodyBox, new FrameLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT));
        LinearLayout.LayoutParams sp = new LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, 0, 1f);
        rootSheet.addView(bodyScroll, sp);

        footerBar = new LinearLayout(ctx);
        footerBar.setOrientation(LinearLayout.HORIZONTAL);
        footerBar.setGravity(Gravity.CENTER_VERTICAL);
        footerBar.setPadding(0, px(6), 0, 0);
        rootSheet.addView(footerBar);

        padHintView = new TextView(ctx);
        padHintView.setTextColor(COL_MUTED);
        padHintView.setTextSize(11);
        padHintView.setText("Touch cards directly or use D-Pad / Stick + Confirm (A) • Back (B)");
        padHintView.setPadding(0, px(4), 0, 0);
        rootSheet.addView(padHintView);

        FrameLayout.LayoutParams rp = new FrameLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.MATCH_PARENT);
        int marginH = px(18);
        int marginV = px(10);
        rp.setMargins(marginH, marginV, marginH, marginV);
        addView(rootSheet, rp);

        refresh();
    }

    private int px(int d) {
        return Math.max(1, Math.round(d * dp));
    }

    private static GradientDrawable pillBg(int fill, int stroke, int radius, int strokeW) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(fill);
        g.setCornerRadius(radius);
        if (strokeW > 0) g.setStroke(strokeW, stroke);
        return g;
    }

    private int rarityColor(int r) {
        switch (r) {
            case 1: return COL_CYAN;     // Rare
            case 2: return COL_PURPLE;   // Mythic
            case 3: return COL_GOLD;     // Boss
            case 4: return COL_CRIMSON;  // Curse
            default: return 0xFF94A3B8;  // Common
        }
    }

    private String rarityTag(int r) {
        switch (r) {
            case 1: return "RARE";
            case 2: return "MYTHIC";
            case 3: return "BOSS RELIC";
            case 4: return "CURSE";
            default: return "COMMON";
        }
    }

    public int getCurrentModal() {
        return currentModal;
    }

    public void refresh() {
        if (closing) return;
        String raw = host.getRogueStateJson();
        if (raw == null || raw.isEmpty()) return;
        JSONObject st;
        try {
            st = new JSONObject(raw);
        } catch (Throwable t) {
            return;
        }

        currentModal = st.optInt("modal", MODAL_NONE);
        if (currentModal == MODAL_NONE) {
            dismissSelf(false);
            return;
        }
        if (currentModal != prevModal) {
            inspectingBuild = false;
            pendingConfirm = null;
            focusIdx = 0;
            prevModal = currentModal;
        }

        boolean enabled = st.optBoolean("enabled", true);
        boolean active = st.optBoolean("active", false);
        int act = st.optInt("act", 1);
        int stage = st.optInt("stage", 0);
        int coins = st.optInt("coins", 0);
        int shards = st.optInt("shards", 0);
        int hp = st.optInt("hp", 1000);
        int maxHp = st.optInt("max_hp", 1000);
        int atk = st.optInt("atk_pct", 100);
        int def = st.optInt("def_pct", 0);
        int crit = st.optInt("crit_pct", 0);
        int life = st.optInt("lifesteal_pct", 0);
        String starter = st.optString("starter", "Kyo");
        String banner = st.optString("banner", "");

        if (active) {
            statsStrip.setText(String.format(Locale.US,
                "ACT %d  STG %d  •  HP %d/%d  •  COINS %d  •  SHARDS %d",
                act, stage, hp, maxHp, coins, shards));
        } else {
            statsStrip.setText(String.format(Locale.US, "SOUL SHARDS: %d  •  BEST STAGE: %d",
                shards, st.optInt("best_stage", 0)));
        }
        bannerView.setText(banner);

        navTargets.clear();
        bodyBox.removeAllViews();
        footerBar.removeAllViews();

        boolean canInspect = active && (currentModal == MODAL_DRAFT || currentModal == MODAL_PATH ||
            currentModal == MODAL_SHOP || currentModal == MODAL_SANCTUARY ||
            currentModal == MODAL_EVENT || currentModal == MODAL_VICTORY);
        if (pendingConfirm != null) {
            renderConfirmChoice(pendingConfirm);
        } else if (canInspect && inspectingBuild) {
            titleView.setText("ACTIVE BUILD, BUFFS & DEBUFFS");
            renderDetailedBuildAndStats(st);
            addActionButton(footerBar, "<- Back to Choices (B)", COL_CRIMSON, inspectToggleRun(false));
        } else {
            switch (currentModal) {
                case MODAL_STARTER:
                    titleView.setText("CRIMSON TRIAL • OPENING BOON (" + starter.toUpperCase(Locale.US) + ")");
                    renderStarter(st);
                    break;
                case MODAL_DRAFT:
                    titleView.setText("RELIC DRAFT • CHOOSE ONE BLESSING");
                    renderDraft(st);
                    break;
                case MODAL_PATH:
                    titleView.setText(String.format(Locale.US, "ACT %d • CHOOSE NEXT ENCOUNTER (STAGE %d)", act, stage + 1));
                    renderPaths(st);
                    break;
                case MODAL_SHOP:
                    titleView.setText("BLACK MARKET • COINS: " + coins);
                    renderShop(st);
                    break;
                case MODAL_SANCTUARY:
                    titleView.setText("DOJO SANCTUARY • RECOVERY & FORGE");
                    renderSanctuary(st);
                    break;
                case MODAL_EVENT:
                    titleView.setText("DIMENSIONAL ANOMALY");
                    renderEvent(st);
                    break;
                case MODAL_VICTORY:
                    titleView.setText("CRIMSON TRIAL • VICTORY!");
                    renderVictory(st);
                    break;
                case MODAL_GAMEOVER:
                    titleView.setText("RUN ENDED • SUMMARY");
                    renderGameOver(st);
                    break;
                case MODAL_RESUME:
                    titleView.setText("CRIMSON TRIAL • RESUME SUSPENDED RUN?");
                    renderResume(st);
                    break;
                case MODAL_HUB:
                default:
                    titleView.setText(enabled ? "CRIMSON TRIAL HUB • [ROGUELIKE ON]" : "CRIMSON TRIAL HUB • [VANILLA SURVIVAL]");
                    renderHub(st);
                    break;
            }
            if (canInspect) {
                addActionButton(footerBar, "Build & Buffs", 0xFF1E3A8A, inspectToggleRun(true));
            }
        }

        // Compact active stats summary footer if in run
        if (active && currentModal != MODAL_HUB && currentModal != MODAL_GAMEOVER) {
            TextView buildLine = new TextView(getContext());
            buildLine.setTextColor(COL_MUTED);
            buildLine.setTextSize(11);
            buildLine.setText(String.format(Locale.US, "ATK %d%% • DEF %d%% • CRIT %d%% • VAMP %d%%", atk, def, crit, life));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f);
            footerBar.addView(buildLine, 0, lp);
        }

        if (focusIdx >= navTargets.size()) focusIdx = Math.max(0, navTargets.size() - 1);
        updateFocusStyles();
        requestFocus();
    }

    private void act(int action, int p1, int p2) {
        if (host.sendRogueAction(action, p1, p2)) {
            ui.post(new Runnable() {
                @Override
                public void run() {
                    refresh();
                }
            });
        }
    }

    private Runnable actRun(final int action, final int p1, final int p2) {
        return new Runnable() {
            @Override
            public void run() {
                act(action, p1, p2);
            }
        };
    }

    private Runnable hubTabRun(final int tab) {
        return new Runnable() {
            @Override
            public void run() {
                hubTab = tab;
                focusIdx = 0;
                refresh();
            }
        };
    }

    private Runnable inspectToggleRun(final boolean open) {
        return new Runnable() {
            @Override
            public void run() {
                inspectingBuild = open;
                pendingConfirm = null;
                focusIdx = 0;
                refresh();
            }
        };
    }

    private Runnable noopRun() {
        return new Runnable() {
            @Override
            public void run() {
            }
        };
    }

    private Runnable confirmPickRun(final String badge, final int badgeColor, final String heading,
                                    final String desc, final String detail, final String confirmLabel,
                                    final int confirmColor, final JSONArray statChanges,
                                    final int action, final int p1, final int p2) {
        return new Runnable() {
            @Override
            public void run() {
                savedFocusBeforeConfirm = focusIdx;
                pendingConfirm = new PendingChoice(badge, badgeColor, heading, desc, detail,
                    confirmLabel, confirmColor, statChanges, action, p1, p2);
                focusIdx = 0;
                refresh();
            }
        };
    }

    private void renderConfirmChoice(final PendingChoice pc) {
        titleView.setText("CONFIRM SELECTION • REVIEW STAT CHANGES");

        LinearLayout itemBox = addSectionBox(bodyBox, pc.badge != null ? pc.badge : "SELECTED CHOICE", pc.badgeColor, false);
        addBoxLine(itemBox, pc.heading, COL_TEXT, true);
        if (pc.desc != null && !pc.desc.isEmpty()) {
            addBoxLine(itemBox, pc.desc, 0xFFE2E8F0, false);
        }
        if (pc.detail != null && !pc.detail.isEmpty()) {
            addBoxLine(itemBox, pc.detail, 0xFF94A3B8, false);
        }

        LinearLayout diffBox = addSectionBox(bodyBox, "WHAT WILL CHANGE ON YOUR STATS", COL_CYAN, false);
        int statRows = 0;
        JSONArray arr = pc.statChanges;
        if (arr != null && arr.length() > 0) {
            Context ctx = getContext();
            for (int i = 0; i < arr.length(); i++) {
                JSONObject r = arr.optJSONObject(i);
                if (r == null) continue;
                String lbl = r.optString("label", "");
                String bef = r.optString("before", "");
                String aft = r.optString("after", "");
                String del = r.optString("delta", "");
                int tone = r.optInt("tone", 0);

                if ("Note".equals(lbl)) {
                    addBoxLine(diffBox, "• " + aft, COL_GOLD, false);
                    statRows++;
                    continue;
                }

                statRows++;
                LinearLayout row = new LinearLayout(ctx);
                row.setOrientation(LinearLayout.HORIZONTAL);
                row.setGravity(Gravity.CENTER_VERTICAL);
                row.setPadding(px(4), px(4), px(4), px(4));
                if ((statRows % 2) == 1) row.setBackgroundColor(0x14FFFFFF);

                TextView lv = new TextView(ctx);
                lv.setText(lbl);
                lv.setTextColor(0xFFCBD5E1);
                lv.setTextSize(13);
                lv.setTypeface(Typeface.DEFAULT_BOLD);
                row.addView(lv, new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1.3f));

                TextView mv = new TextView(ctx);
                mv.setText(bef + "   ->   " + aft);
                mv.setTextColor(COL_TEXT);
                mv.setTextSize(13);
                mv.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
                row.addView(mv, new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1.3f));

                TextView dv = new TextView(ctx);
                dv.setText(del);
                dv.setTextSize(13);
                dv.setTypeface(Typeface.DEFAULT_BOLD);
                dv.setGravity(Gravity.END);
                int dcol = (tone > 0) ? 0xFF4ADE80 : (tone < 0 ? 0xFFF87171 : COL_GOLD);
                dv.setTextColor(dcol);
                row.addView(dv, new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 0.9f));

                diffBox.addView(row, new LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT));
            }
        }
        if (statRows == 0) {
            addBoxLine(diffBox, "No direct numerical stat changes (activates special passive / rule above).", 0xFFCBD5E1, false);
        }

        addActionButton(footerBar, pc.confirmLabel + " (A)", pc.confirmColor, new Runnable() {
            @Override
            public void run() {
                int actCode = pc.action;
                int p1 = pc.p1;
                int p2 = pc.p2;
                pendingConfirm = null;
                focusIdx = 0;
                act(actCode, p1, p2);
            }
        });
        addActionButton(footerBar, "Cancel / Back (B)", 0xFF334155, new Runnable() {
            @Override
            public void run() {
                pendingConfirm = null;
                focusIdx = savedFocusBeforeConfirm;
                refresh();
            }
        });
    }

    private void addNav(View v, final Runnable onActivate, Runnable onStyle) {
        final int idx = navTargets.size();
        navTargets.add(new NavTarget(v, onActivate, onStyle));
        v.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View view) {
                focusIdx = idx;
                updateFocusStyles();
                onActivate.run();
            }
        });
    }

    private void updateFocusStyles() {
        for (int i = 0; i < navTargets.size(); i++) {
            navTargets.get(i).onStyleUpdate.run();
        }
        if (focusIdx >= 0 && focusIdx < navTargets.size()) {
            final View fv = navTargets.get(focusIdx).view;
            bodyScroll.post(new Runnable() {
                @Override
                public void run() {
                    int[] loc = new int[2];
                    int[] sloc = new int[2];
                    fv.getLocationInWindow(loc);
                    bodyScroll.getLocationInWindow(sloc);
                    if (loc[1] >= sloc[1] && loc[1] < sloc[1] + bodyScroll.getHeight()) return;
                    if (fv.getTop() > 0 && fv.getParent() != footerBar) {
                        bodyScroll.smoothScrollTo(0, Math.max(0, fv.getTop() - px(24)));
                    }
                }
            });
        }
    }

    private LinearLayout makeHorizontalCardsRow() {
        LinearLayout row = new LinearLayout(getContext());
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.TOP);
        bodyBox.addView(row, new LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT));
        return row;
    }

    private void addSelectableCard(LinearLayout parent, String badge, final int badgeColor, String heading, String desc,
                                   String footerTag, boolean horizontalWeight, boolean dimDisabled, Runnable onPick) {
        addDetailedCard(parent, badge, badgeColor, heading, desc, null, null, footerTag, horizontalWeight, dimDisabled, onPick);
    }

    private void addDetailedCard(LinearLayout parent, String badge, final int badgeColor, String heading, String desc,
                                 String detail, String preview, String footerTag,
                                 boolean horizontalWeight, boolean dimDisabled, Runnable onPick) {
        Context ctx = getContext();
        final int myIdx = navTargets.size();
        final LinearLayout card = new LinearLayout(ctx);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(px(11), px(9), px(11), px(9));
        if (dimDisabled) card.setAlpha(0.48f);

        TextView bdg = new TextView(ctx);
        bdg.setText(badge);
        bdg.setTextColor(badgeColor);
        bdg.setTextSize(10);
        bdg.setTypeface(Typeface.DEFAULT_BOLD);
        card.addView(bdg);

        TextView h = new TextView(ctx);
        h.setText(heading);
        h.setTextColor(COL_TEXT);
        h.setTextSize(14);
        h.setTypeface(Typeface.DEFAULT_BOLD);
        h.setPadding(0, px(3), 0, px(3));
        card.addView(h);

        TextView d = new TextView(ctx);
        d.setText(desc);
        d.setTextColor(0xFFE2E8F0);
        d.setTextSize(12);
        d.setPadding(0, 0, 0, px(4));
        card.addView(d);

        if (detail != null && !detail.isEmpty()) {
            TextView dt = new TextView(ctx);
            dt.setText(detail);
            dt.setTextColor(0xFF94A3B8);
            dt.setTextSize(11);
            dt.setPadding(0, px(2), 0, px(4));
            card.addView(dt);
        }

        if (preview != null && !preview.isEmpty()) {
            TextView pv = new TextView(ctx);
            pv.setText(preview);
            pv.setTextColor(COL_CYAN);
            pv.setTextSize(11);
            pv.setTypeface(Typeface.DEFAULT_BOLD);
            pv.setPadding(0, px(1), 0, px(4));
            card.addView(pv);
        }

        if (footerTag != null && !footerTag.isEmpty()) {
            TextView ft = new TextView(ctx);
            ft.setText(footerTag);
            ft.setTextColor(COL_GOLD);
            ft.setTextSize(11);
            ft.setTypeface(Typeface.DEFAULT_BOLD);
            card.addView(ft);
        }

        LinearLayout.LayoutParams lp = horizontalWeight
            ? new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f)
            : new LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT);
        lp.setMargins(px(4), px(4), px(4), px(6));
        parent.addView(card, lp);

        Runnable styler = new Runnable() {
            @Override
            public void run() {
                boolean focused = (focusIdx == myIdx);
                card.setBackground(pillBg(focused ? COL_CARD_HI : COL_CARD,
                    focused ? COL_GOLD : (badgeColor & 0x00FFFFFF) | 0x66000000,
                    px(10), focused ? px(2) : px(1)));
            }
        };
        addNav(card, onPick, styler);
    }

    private LinearLayout addSectionBox(LinearLayout parent, String title, int accentColor, boolean horizontalWeight) {
        Context ctx = getContext();
        LinearLayout box = new LinearLayout(ctx);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(px(11), px(8), px(11), px(8));
        box.setBackground(pillBg(COL_CARD, (accentColor & 0x00FFFFFF) | 0x66000000, px(9), px(1)));

        TextView hd = new TextView(ctx);
        hd.setText(title);
        hd.setTextColor(accentColor);
        hd.setTextSize(11);
        hd.setTypeface(Typeface.DEFAULT_BOLD);
        hd.setPadding(0, 0, 0, px(4));
        box.addView(hd);

        LinearLayout.LayoutParams lp = horizontalWeight
            ? new LinearLayout.LayoutParams(0, LayoutParams.WRAP_CONTENT, 1f)
            : new LinearLayout.LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT);
        lp.setMargins(px(4), px(3), px(4), px(5));
        parent.addView(box, lp);
        return box;
    }

    private void addBoxLine(LinearLayout box, String text, int color, boolean bold) {
        TextView tv = new TextView(getContext());
        tv.setText(text);
        tv.setTextColor(color);
        tv.setTextSize(12);
        if (bold) tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setPadding(0, px(1), 0, px(2));
        box.addView(tv);
    }

    private void addActionButton(LinearLayout parent, String text, final int fillColor, Runnable onClick) {
        Context ctx = getContext();
        final int myIdx = navTargets.size();
        final Button btn = new Button(ctx);
        btn.setText(text);
        btn.setTextColor(COL_TEXT);
        btn.setTextSize(12);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setAllCaps(false);
        btn.setPadding(px(14), px(6), px(14), px(6));
        btn.setMinimumHeight(px(36));

        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT);
        lp.setMargins(px(4), 0, px(4), 0);
        parent.addView(btn, lp);

        Runnable styler = new Runnable() {
            @Override
            public void run() {
                boolean focused = (focusIdx == myIdx);
                btn.setBackground(pillBg(fillColor, focused ? COL_GOLD : 0x55FFFFFF, px(8), focused ? px(2) : px(1)));
            }
        };
        addNav(btn, onClick, styler);
    }

    // -----------------------------------------------------------------------
    // Screen Renderers
    // -----------------------------------------------------------------------
    private void renderStarter(JSONObject st) {
        TextView hint = new TextView(getContext());
        hint.setTextColor(0xFFCBD5E1);
        hint.setTextSize(12);
        hint.setText("Pick 1 Starting Stance Relic to launch Stage 1 (tapping opens confirmation with full stat changes). Optionally toggle Risk Covenants below:");
        hint.setPadding(0, 0, 0, px(6));
        bodyBox.addView(hint);

        LinearLayout cardsRow = makeHorizontalCardsRow();
        JSONArray draft = st.optJSONArray("draft");
        if (draft != null) {
            for (int i = 0; i < draft.length(); i++) {
                JSONObject r = draft.optJSONObject(i);
                if (r == null) continue;
                final int idx = i;
                int rar = r.optInt("rarity", 0);
                String cat = r.optString("cat", "");
                String badge = cat.isEmpty() ? rarityTag(rar) : (rarityTag(rar) + " • " + cat.toUpperCase(Locale.US));
                String name = r.optString("name");
                String desc = r.optString("desc");
                String detail = r.optString("detail", "");
                addDetailedCard(cardsRow, badge, rarityColor(rar),
                    name, desc, detail, r.optString("preview", ""),
                    "Review & Confirm Start ->", true, false,
                    confirmPickRun(badge, rarityColor(rar), name, desc, detail,
                        "Start Run with " + name, 0xFF15803D, r.optJSONArray("stat_changes"),
                        ACT_PICK_STARTER, idx, 0));
            }
        }

        int covMask = st.optInt("covenant_mask", 0);
        int shardBonus = 0;
        JSONArray covs = st.optJSONArray("covenants");
        if (covs != null) {
            for (int i = 0; i < covs.length(); i++) {
                JSONObject c = covs.optJSONObject(i);
                if (c != null && c.optBoolean("on", false)) shardBonus += c.optInt("shard_pct", 0);
            }
        }
        TextView covTitle = new TextView(getContext());
        covTitle.setTextColor(COL_CRIMSON);
        covTitle.setTextSize(12);
        covTitle.setTypeface(Typeface.DEFAULT_BOLD);
        covTitle.setText(String.format(Locale.US,
            "OPTIONAL RISK COVENANTS (Tap to toggle • Active Shard Bonus: +%d%%):", shardBonus));
        covTitle.setPadding(0, px(8), 0, px(4));
        bodyBox.addView(covTitle);

        if (covs != null && covs.length() > 0) {
            LinearLayout cr1 = makeHorizontalCardsRow();
            LinearLayout cr2 = makeHorizontalCardsRow();
            for (int i = 0; i < covs.length(); i++) {
                JSONObject c = covs.optJSONObject(i);
                if (c == null) continue;
                final int bit = c.optInt("bit", i);
                boolean on = c.optBoolean("on", false);
                String nm = c.optString("name", "Covenant");
                addDetailedCard(i < 2 ? cr1 : cr2,
                    on ? "COVENANT ON" : "OPTIONAL RISK",
                    on ? COL_CRIMSON : COL_MUTED,
                    (on ? "[ON] " : "[ ] ") + nm,
                    c.optString("short", ""),
                    c.optString("detail", ""),
                    null,
                    on ? "Active (+Shards)" : "Tap to Enable",
                    true, false, actRun(ACT_TOGGLE_COVENANT, bit, 0));
            }
        } else {
            String[] covNames = {"Frailty (-20% Max HP, +25% Shards)", "Fury (+25% Foe ATK/HP, +30% Shards)",
                "Poverty (-35% Coins, +25% Shards)", "Ruthless (+1 AI Rank & Boss Mutator, +35% Shards)"};
            LinearLayout covRow = makeHorizontalCardsRow();
            for (int i = 0; i < 4; i++) {
                final int bit = i;
                boolean on = (covMask & (1 << i)) != 0;
                addActionButton(covRow, (on ? "[ON] " : "[ ] ") + covNames[i].split(" \\(")[0],
                    on ? 0xFF7F1D1D : 0xFF1E293B, actRun(ACT_TOGGLE_COVENANT, bit, 0));
            }
        }

        addActionButton(footerBar, "Cancel Run (B)", 0xFF334155, actRun(ACT_CLOSE_MODAL, 0, 0));
    }

    private void renderDraft(JSONObject st) {
        LinearLayout row = makeHorizontalCardsRow();
        JSONArray draft = st.optJSONArray("draft");
        if (draft != null) {
            for (int i = 0; i < draft.length(); i++) {
                JSONObject r = draft.optJSONObject(i);
                if (r == null) continue;
                final int idx = i;
                int rar = r.optInt("rarity", 0);
                int owned = r.optInt("owned", 0);
                String cat = r.optString("cat", "");
                String badge = cat.isEmpty() ? rarityTag(rar) : (rarityTag(rar) + " • " + cat.toUpperCase(Locale.US));
                String foot = owned > 0 ? ("Owned x" + owned + " -> Stack x" + (owned + 1)) : "New Relic";
                String name = r.optString("name");
                String desc = r.optString("desc");
                String detail = r.optString("detail", "");
                addDetailedCard(row, badge, rarityColor(rar),
                    name, desc, detail, r.optString("preview", ""),
                    foot, true, false,
                    confirmPickRun(badge, rarityColor(rar), name, desc, detail,
                        "Confirm Pick: " + name, 0xFF15803D, r.optJSONArray("stat_changes"),
                        ACT_PICK_DRAFT, idx, 0));
            }
        }

        int rerolls = st.optInt("rerolls_left", 0);
        int coins = st.optInt("coins", 0);
        String rerollLabel = rerolls > 0 ? ("Reroll Draft (Free x" + rerolls + ")") : ("Reroll Draft (40 Coins)");
        addActionButton(footerBar, rerollLabel, (rerolls > 0 || coins >= 40) ? 0xFF1E3A8A : 0xFF1E293B,
            actRun(ACT_REROLL_DRAFT, 0, 0));
        JSONObject salv = st.optJSONObject("salvage_preview");
        addActionButton(footerBar, "Salvage (+35 Coins & +80 HP)", 0xFF14532D,
            confirmPickRun("SALVAGE DRAFT", COL_EMERALD, "Salvage Relic Draft",
                "Skip drafting a Relic and instead take +35 Coins & +80 HP.",
                "Proceeds immediately to the next Stage path choice.",
                "Confirm Salvage", 0xFF14532D, salv != null ? salv.optJSONArray("stat_changes") : null,
                ACT_SALVAGE_DRAFT, 0, 0));
        addActionButton(footerBar, "Save & Exit Run", 0xFF0F766E,
            actRun(ACT_SUSPEND_RUN, 0, 0));
    }

    private void renderPaths(JSONObject st) {
        LinearLayout row = makeHorizontalCardsRow();
        JSONArray paths = st.optJSONArray("paths");
        if (paths != null) {
            for (int i = 0; i < paths.length(); i++) {
                JSONObject p = paths.optJSONObject(i);
                if (p == null) continue;
                final int idx = i;
                int kind = p.optInt("kind", 0);
                int col = COL_TEXT;
                String tag = "ENCOUNTER";
                if (kind == 0) { tag = "STANDARD"; col = COL_TEXT; }
                else if (kind == 1) { tag = "ELITE DUEL"; col = COL_CRIMSON; }
                else if (kind == 2) { tag = "2v1 TAG AMBUSH"; col = COL_PURPLE; }
                else if (kind == 3) { tag = "SANCTUARY"; col = COL_EMERALD; }
                else if (kind == 4) { tag = "BLACK MARKET"; col = COL_GOLD; }
                else if (kind == 5) { tag = "ANOMALY"; col = COL_CYAN; }
                else if (kind == 6) { tag = "ACT BOSS"; col = COL_GOLD; }
                addDetailedCard(row, tag, col,
                    p.optString("title"), p.optString("sub"),
                    p.optString("detail", ""), null,
                    "Reward: " + p.optString("reward"),
                    true, false, actRun(ACT_PICK_PATH, idx, 0));
            }
        }
        addActionButton(footerBar, "Save & Exit Run", 0xFF0F766E,
            actRun(ACT_SUSPEND_RUN, 0, 0));
    }

    private void renderShop(JSONObject st) {
        int coins = st.optInt("coins", 0);
        JSONArray shop = st.optJSONArray("shop");
        if (shop != null) {
            LinearLayout row1 = makeHorizontalCardsRow();
            LinearLayout row2 = makeHorizontalCardsRow();
            for (int i = 0; i < shop.length(); i++) {
                JSONObject it = shop.optJSONObject(i);
                if (it == null) continue;
                final int idx = i;
                boolean sold = it.optBoolean("sold", false);
                int price = it.optInt("price", 0);
                int rar = it.optInt("rarity", 1);
                int owned = it.optInt("owned", 0);
                String cat = it.optString("cat", "");
                boolean canBuy = !sold && coins >= price;
                String badge = sold ? "SOLD OUT" : (cat.isEmpty() ? rarityTag(rar) : (rarityTag(rar) + " • " + cat.toUpperCase(Locale.US)));
                String foot = sold ? "Purchased" : (price + " Coins" + (owned > 0 ? (" • Owned x" + owned) : "") + (coins < price ? " (Need more Coins)" : ""));
                String name = it.optString("name");
                String desc = it.optString("desc");
                String detail = it.optString("detail", "");
                Runnable pick = canBuy
                    ? confirmPickRun(badge, rarityColor(rar), name, desc, detail,
                        "Buy for " + price + " Coins", 0xFF15803D, it.optJSONArray("stat_changes"),
                        ACT_BUY_SHOP, idx, 0)
                    : noopRun();
                addDetailedCard(i < 3 ? row1 : row2, badge, sold ? COL_MUTED : rarityColor(rar),
                    name, desc, detail, it.optString("preview", ""),
                    foot, true, !canBuy, pick);
            }
        }
        int rCost = st.optInt("shop_reroll_cost", 35);
        addActionButton(footerBar, "Restock (" + rCost + " Coins)", coins >= rCost ? 0xFF1E3A8A : 0xFF1E293B,
            actRun(ACT_REROLL_SHOP, 0, 0));
        addActionButton(footerBar, "Leave Shop -> Next Path", 0xFF7F1D1D,
            actRun(ACT_LEAVE_SHOP, 0, 0));
        addActionButton(footerBar, "Save & Exit Run", 0xFF0F766E,
            actRun(ACT_SUSPEND_RUN, 0, 0));
    }

    private void renderSanctuary(JSONObject st) {
        LinearLayout row = makeHorizontalCardsRow();
        int hp = st.optInt("hp", 1000);
        int maxHp = st.optInt("max_hp", 1000);
        int healAmt = maxHp / 2;
        int healedHp = Math.min(maxHp, hp + healAmt);
        int senzuNewMax = Math.min(3500, maxHp + 120);
        int senzuNewHp = Math.min(senzuNewMax, hp + 180);

        int curseCount = 0;
        JSONArray owned = st.optJSONArray("owned_relics");
        if (owned != null) {
            for (int i = 0; i < owned.length(); i++) {
                JSONObject r = owned.optJSONObject(i);
                if (r != null && r.optBoolean("is_curse", false)) curseCount += r.optInt("stacks", 1);
            }
        }
        JSONObject sd = st.optJSONObject("stats_detail");
        int startTenths = (sd != null) ? sd.optInt("start_power_tenths", 0) : 0;
        int nextTenths = Math.min(50, startTenths + 10);
        JSONArray sancArr = st.optJSONArray("sanctuary_options");
        JSONArray ch0 = (sancArr != null && sancArr.optJSONObject(0) != null) ? sancArr.optJSONObject(0).optJSONArray("stat_changes") : null;
        JSONArray ch1 = (sancArr != null && sancArr.optJSONObject(1) != null) ? sancArr.optJSONObject(1).optJSONArray("stat_changes") : null;
        JSONArray ch2 = (sancArr != null && sancArr.optJSONObject(2) != null) ? sancArr.optJSONObject(2).optJSONArray("stat_changes") : null;

        String det0 = "Restores +" + healAmt + " HP immediately and removes 1 stack from any active Curse (Fragile -> Sealed Ki -> Brittle).";
        addDetailedCard(row, "REST & PURIFY", COL_EMERALD, "Meditate at Shrine",
            "Heal +50% Max HP & cleanse 1 Curse stack.", det0,
            String.format(Locale.US, "Preview: HP %d -> %d/%d | Curses: %d -> %d",
                hp, healedHp, maxHp, curseCount, Math.max(0, curseCount - 1)),
            "Recovery", true, false,
            confirmPickRun("REST & PURIFY", COL_EMERALD, "Meditate at Shrine",
                "Heal +50% Max HP & cleanse 1 Curse stack.", det0,
                "Confirm Meditate", 0xFF15803D, ch0, ACT_PICK_SANCTUARY, 0, 0));

        String det1 = "Permanently raises Max HP ceiling for every remaining fight and heals +180 carry-over HP right away.";
        addDetailedCard(row, "BODY FORGE", COL_CYAN, "Senzu Vitalization",
            "Gain Senzu Flask (+120 Max HP & +180 HP heal).", det1,
            String.format(Locale.US, "Preview: Max HP %d -> %d | HP %d -> %d/%d",
                maxHp, senzuNewMax, hp, senzuNewHp, senzuNewMax),
            "Durability", true, false,
            confirmPickRun("BODY FORGE", COL_CYAN, "Senzu Vitalization",
                "Gain Senzu Flask (+120 Max HP & +180 HP heal).", det1,
                "Confirm Senzu Flask", 0xFF0E7490, ch1, ACT_PICK_SANCTUARY, 1, 0));

        String det2 = "Grants a Power Capacitor Relic (start every round with +1 extra Power bar; total starting Stocks cap at 5.0).";
        addDetailedCard(row, "METER TRAINING", COL_GOLD, "Power Capacitor",
            "+1 Starting Power Stock in all future battles.", det2,
            String.format(Locale.US, "Preview: Starting Stocks %.1f -> %.1f (cap 5.0)",
                startTenths / 10.0f, nextTenths / 10.0f),
            startTenths >= 50 ? "At Cap (5.0)" : "Meter Offense", true, false,
            confirmPickRun("METER TRAINING", COL_GOLD, "Power Capacitor",
                "+1 Starting Power Stock in all future battles.", det2,
                "Confirm Meter Training", 0xFFB45309, ch2, ACT_PICK_SANCTUARY, 2, 0));

        addActionButton(footerBar, "Save & Exit Run", 0xFF0F766E,
            actRun(ACT_SUSPEND_RUN, 0, 0));
    }

    private void renderEvent(JSONObject st) {
        JSONObject ev = st.optJSONObject("event");
        if (ev == null) return;
        String evTitle = ev.optString("title", "Dimensional Anomaly");
        TextView flav = new TextView(getContext());
        flav.setText(ev.optString("flavor"));
        flav.setTextColor(0xFFCBD5E1);
        flav.setTextSize(13);
        flav.setPadding(0, 0, 0, px(8));
        bodyBox.addView(flav);

        JSONArray opts = ev.optJSONArray("options");
        if (opts != null) {
            LinearLayout row = makeHorizontalCardsRow();
            for (int i = 0; i < opts.length(); i++) {
                JSONObject o = opts.optJSONObject(i);
                if (o == null) continue;
                final int idx = i;
                String lbl = o.optString("label");
                String dsc = o.optString("desc");
                addDetailedCard(row, "CHOICE " + (i + 1), COL_CYAN,
                    lbl, dsc, null, null,
                    "Review & Confirm", true, false,
                    confirmPickRun(evTitle.toUpperCase(Locale.US) + " • CHOICE " + (i + 1), COL_CYAN,
                        lbl, dsc, "", "Confirm Choice", 0xFF0E7490, o.optJSONArray("stat_changes"),
                        ACT_PICK_EVENT, idx, 0));
            }
        }
        addActionButton(footerBar, "Save & Exit Run", 0xFF0F766E,
            actRun(ACT_SUSPEND_RUN, 0, 0));
    }

    private void renderVictory(JSONObject st) {
        TextView msg = new TextView(getContext());
        msg.setTextColor(COL_GOLD);
        msg.setTextSize(15);
        msg.setTypeface(Typeface.DEFAULT_BOLD);
        msg.setText(String.format(Locale.US,
            "Evil Ash has fallen! Stage 15 Cleared!\nTotal Damage Dealt: %d • Max Combo Damage: %d • Soul Shards Earned: +%d\n\nEnter Endless Abyss (Stage 16+ with a Final Boss Relic) or Bank Victory?",
            st.optInt("total_dmg", 0), st.optInt("max_combo_dmg", 0), st.optInt("shards_earned", 0)));
        msg.setPadding(px(8), px(8), px(8), px(12));
        bodyBox.addView(msg);

        LinearLayout row = makeHorizontalCardsRow();
        addSelectableCard(row, "ENDLESS MODE", COL_PURPLE, "Enter Endless Abyss",
            "Claim a Boss Relic and push into scaling Stage 16+ Endless battles!", "High Risk / Shards", true, false,
            confirmPickRun("ENDLESS MODE", COL_PURPLE, "Enter Endless Abyss",
                "Claim a Final Boss Relic and continue into scaling Stage 16+ Endless battles!",
                "You can still Save & Exit later between fights.", "Enter Endless Abyss", 0xFF6B21A8,
                null, ACT_BOSS_CONTINUE, 1, 0));
        addSelectableCard(row, "COMPLETE RUN", COL_EMERALD, "Bank Victory & Return",
            "Lock in your Crimson Trial win, keep all Soul Shards, and return to Menu.", "Safe Clear", true, false,
            confirmPickRun("COMPLETE RUN", COL_EMERALD, "Bank Victory & Return",
                "Ends your current run cleanly, keeping all Soul Shards earned.", "",
                "Complete Run", 0xFF15803D, null, ACT_BOSS_CONTINUE, 0, 0));
        addActionButton(footerBar, "Save & Exit Run", 0xFF0F766E,
            actRun(ACT_SUSPEND_RUN, 0, 0));
    }

    private void renderResume(JSONObject st) {
        String sFighter = st.optString("saved_starter", "Fighter");
        int sAct = st.optInt("saved_act", 1);
        int sStage = st.optInt("saved_stage", 0);
        int sHp = st.optInt("saved_hp", 1000);
        int sMaxHp = st.optInt("saved_max_hp", 1000);
        int sCoins = st.optInt("saved_coins", 0);
        int sRelics = st.optInt("saved_relics", 0);
        String sWhere = st.optString("saved_where", "Checkpoint");

        TextView info = new TextView(getContext());
        info.setTextColor(COL_GOLD);
        info.setTextSize(13);
        info.setText(String.format(Locale.US,
            "Saved Checkpoint Found:\nFighter: %s   •   Act %d Stage %d (%s)   •   HP: %d/%d   •   Coins: %d   •   Relics: %d",
            sFighter, sAct, sStage, sWhere, sHp, sMaxHp, sCoins, sRelics));
        info.setPadding(px(6), px(4), px(6), px(10));
        bodyBox.addView(info);

        LinearLayout row = makeHorizontalCardsRow();
        addSelectableCard(row, "CONTINUE", COL_EMERALD, "Resume Saved Run",
            String.format(Locale.US, "Pick up right at %s (Act %d Stage %d) with all Relics, HP, and Coins intact.", sWhere, sAct, sStage),
            "Keep Progress", true, false, actRun(ACT_RESUME_CHOICE, 1, 0));
        addSelectableCard(row, "OVERWRITE", COL_CRIMSON, "Start Fresh Run",
            "Discard this saved checkpoint and pick a new fighter from the start.",
            "Deletes Save", true, false, actRun(ACT_RESUME_CHOICE, 0, 0));

        addActionButton(footerBar, "Back to Menu (B)", 0xFF334155, actRun(ACT_CLOSE_MODAL, 0, 0));
    }

    private void renderGameOver(JSONObject st) {
        TextView sum = new TextView(getContext());
        sum.setTextColor(COL_TEXT);
        sum.setTextSize(14);
        sum.setText(String.format(Locale.US,
            "Fighter: %s\nStages Cleared: %d\nTotal Damage Dealt: %d\nBest Single Combo: %d dmg\nSoul Shards Banked: +%d (Total: %d)\n\nUpgrade the Crimson Altar in the Hub before your next run!",
            st.optString("starter"), st.optInt("stages_cleared", 0), st.optInt("total_dmg", 0),
            st.optInt("max_combo_dmg", 0), st.optInt("shards_earned", 0), st.optInt("shards", 0)));
        sum.setPadding(px(8), px(6), px(8), px(10));
        bodyBox.addView(sum);

        addActionButton(footerBar, "Return to Mission Menu", COL_CRIMSON, actRun(ACT_CLOSE_MODAL, 0, 0));
    }

    private int debuffColor(String source) {
        if ("CURSE".equals(source)) return 0xFFF87171;
        if ("COVENANT".equals(source)) return 0xFFFB923C;
        if ("FOE MUTATOR".equals(source)) return 0xFFC084FC;
        if ("RELIC RISK".equals(source)) return COL_GOLD;
        return 0xFFCBD5E1;
    }

    private void renderDetailedBuildAndStats(JSONObject st) {
        boolean active = st.optBoolean("active", false);
        JSONObject sd = st.optJSONObject("stats_detail");
        JSONArray altar = st.optJSONArray("passive_altar");
        JSONArray owned = st.optJSONArray("owned_relics");
        JSONArray debuffs = st.optJSONArray("active_debuffs");

        if (!active) {
            LinearLayout idleBox = addSectionBox(bodyBox, "RUN STATUS", COL_MUTED, false);
            if (st.optBoolean("saved_run", false)) {
                addBoxLine(idleBox, String.format(Locale.US,
                    "SUSPENDED CHECKPOINT: %s • Act %d Stage %d (%s) • HP %d/%d • Coins %d • Relics %d",
                    st.optString("saved_starter", "Fighter"), st.optInt("saved_act", 1),
                    st.optInt("saved_stage", 0), st.optString("saved_where", "Checkpoint"),
                    st.optInt("saved_hp", 1000), st.optInt("saved_max_hp", 1000),
                    st.optInt("saved_coins", 0), st.optInt("saved_relics", 0)), COL_GOLD, true);
                addBoxLine(idleBox, "Open MISSION -> SURVIVAL in KOF XIII to Resume or Start Fresh.", 0xFFCBD5E1, false);
            } else {
                addBoxLine(idleBox, "No active run right now. Open MISSION -> SURVIVAL in KOF XIII to begin!", 0xFFCBD5E1, false);
            }
        } else {
            // Squad & Run Summary
            StringBuilder teamStr = new StringBuilder();
            JSONArray team = st.optJSONArray("team");
            if (team != null) {
                for (int i = 0; i < team.length(); i++) {
                    if (i > 0) teamStr.append(" • ");
                    teamStr.append(team.optString(i));
                }
            }
            if (teamStr.length() == 0) teamStr.append(st.optString("starter", "Fighter"));

            LinearLayout top = addSectionBox(bodyBox, "RUN & TAG SQUAD OVERVIEW", COL_GOLD, false);
            addBoxLine(top, String.format(Locale.US,
                "Lead: %s   •   Squad (%d/3): %s   •   Act %d Stage %d%s",
                st.optString("starter"), (team != null ? team.length() : 1), teamStr.toString(),
                st.optInt("act", 1), st.optInt("stage", 0), st.optBoolean("endless", false) ? " (ENDLESS)" : ""),
                COL_TEXT, true);
            addBoxLine(top, String.format(Locale.US,
                "HP: %d/%d   •   Coins: %d   •   Shards Earned: +%d   •   Damage Dealt: %d   •   Record Combo: %d",
                st.optInt("hp", 1000), st.optInt("max_hp", 1000), st.optInt("coins", 0),
                st.optInt("shards_earned", 0), st.optInt("total_dmg", 0), st.optInt("max_combo_dmg", 0)),
                0xFFCBD5E1, false);

            // Recently Added Item & Stat Changes (this run)
            JSONArray recents = st.optJSONArray("recent_changes");
            LinearLayout recBox = addSectionBox(bodyBox, "RECENTLY ADDED ITEMS & STAT CHANGES", COL_CYAN, false);
            if (recents != null && recents.length() > 0) {
                for (int i = 0; i < recents.length(); i++) {
                    JSONObject rc = recents.optJSONObject(i);
                    if (rc == null) continue;
                    int rStg = rc.optInt("stage", 0);
                    String rSrc = rc.optString("source", "Pickup");
                    String rItem = rc.optString("item", "Item");
                    String rChg = rc.optString("changes", "");
                    addBoxLine(recBox, String.format(Locale.US, "[Stage %d • %s] %s",
                        rStg, rSrc, rItem), COL_GOLD, true);
                    if (!rChg.isEmpty()) {
                        addBoxLine(recBox, "   " + rChg, 0xFF4ADE80, false);
                    }
                }
            } else {
                addBoxLine(recBox, "No recent pickups logged yet in this session — each Starter, Draft Relic, Shop purchase, Sanctuary & Anomaly will record exact Before -> After stat changes here.", 0xFF94A3B8, false);
            }

            JSONObject src = st.optJSONObject("stats_sources");
            if (sd != null) {
                int curMaxHp = st.optInt("max_hp", 1000);
                int postHealPct = sd.optInt("post_heal_pct", 12);
                int postHealHp = Math.max(30, (curMaxHp * postHealPct) / 100);
                String atkBreak = (src != null) ? String.format(Locale.US, " (100%% Base %+d%% Altar %+d%% Items)",
                    src.optInt("atk_altar", 0), src.optInt("atk_items", 0)) : "";
                String hpBreak = (src != null) ? String.format(Locale.US, " (%d Base %+d Altar %+d Items/Cov)",
                    src.optInt("hp_base", 1000), src.optInt("hp_altar", 0), src.optInt("hp_items", 0)) : "";
                String drBreak = (src != null) ? String.format(Locale.US, " (%+d%% Altar %+d%% Items/Debuffs)",
                    src.optInt("dr_altar", 0), src.optInt("dr_items", 0)) : "";
                String pwrBreak = (src != null) ? String.format(Locale.US, " (%.1f Altar %+.1f Relics)",
                    src.optInt("pwr_altar_tenths", 0) / 10.0f, src.optInt("pwr_items_tenths", 0) / 10.0f) : "";
                String coinBreak = (src != null) ? String.format(Locale.US, " (100%% Base %+d%% Altar %+d%% Items/Cov)",
                    src.optInt("coin_altar", 0), src.optInt("coin_items", 0)) : "";

                LinearLayout row1 = makeHorizontalCardsRow();
                LinearLayout off = addSectionBox(row1, "OFFENSE & CRITICALS", COL_CRIMSON, true);
                addBoxLine(off, String.format(Locale.US, "Attack Damage: %d%%%s", sd.optInt("atk_pct", 100), atkBreak), COL_TEXT, true);
                addBoxLine(off, String.format(Locale.US, "Crit Chance: %d%% (Crits hit for 1.65x DMG, cap 80%%)", sd.optInt("crit_pct", 0)), 0xFFCBD5E1, false);
                addBoxLine(off, String.format(Locale.US, "Opening Hit: +%d%%   •   Hyper Drive ATK: +%d%%",
                    sd.optInt("first_hit_pct", 0), sd.optInt("hd_bonus_atk_pct", 0)), 0xFFCBD5E1, false);
                addBoxLine(off, String.format(Locale.US, "Combo Scaling: +%d%%/hit (cap 80%%)   •   vs <35%% HP: +%d%%",
                    sd.optInt("combo_step_pct", 0), sd.optInt("exec_pct", 0)), 0xFFCBD5E1, false);
                addBoxLine(off, String.format(Locale.US, "Guard Crush: %d%%   •   Stun Dmg: %d%%   •   vs Dizzy: +%d%%",
                    sd.optInt("guard_dmg_pct", 100), sd.optInt("stun_dmg_pct", 100), sd.optInt("stun_bonus_atk_pct", 0)), 0xFFCBD5E1, false);
                if (sd.optBoolean("berserker", false)) {
                    addBoxLine(off, "Cornered Fury Active: up to +65% ATK & +25% DR as HP drops", COL_GOLD, false);
                }

                LinearLayout def = addSectionBox(row1, "DEFENSE & SUSTAIN", COL_EMERALD, true);
                int drPct = sd.optInt("def_pct", 0);
                addBoxLine(def, String.format(Locale.US, "Max HP: %d%s", curMaxHp, hpBreak), COL_TEXT, true);
                addBoxLine(def, String.format(Locale.US, "Damage Reduction: %d%%%s (cap 65%%)",
                    drPct, drBreak), drPct >= 0 ? COL_TEXT : 0xFFF87171, true);
                addBoxLine(def, String.format(Locale.US, "Lifesteal: %d%% of hit DMG healed   •   Thorns Reflect: %d%%",
                    sd.optInt("lifesteal_pct", 0), sd.optInt("thorns_pct", 0)), 0xFFCBD5E1, false);
                int guardMit = sd.optInt("guard_mit_pct", 0);
                addBoxLine(def, String.format(Locale.US, "Post-Fight Heal: +%d%% (+%d HP/win)   •   Guard Mit: %s",
                    postHealPct, postHealHp, guardMit > 0 ? ("-" + guardMit + "%") : "0%"), 0xFFCBD5E1, false);
                if (sd.optInt("refund_hp", 0) > 0) {
                    addBoxLine(def, String.format(Locale.US, "Meter Spend Heal: +%d HP (+%d%% stock refund)",
                        sd.optInt("refund_hp", 0), sd.optInt("refund_pct", 0)), 0xFFCBD5E1, false);
                }
                String swState = !sd.optBoolean("second_wind", false) ? "Inactive"
                    : (sd.optBoolean("second_wind_used", false) ? "CONSUMED (Used this run)" : "READY (25% HP + 1.5s Invuln)");
                addBoxLine(def, "Second Wind: " + swState + (sd.optBoolean("stun_immune", false) ? " • Stun Immune" : ""),
                    COL_CYAN, false);
                if (sd.optBoolean("chrono_lock", false)) {
                    addBoxLine(def, "Chrono Anchor: Infinite Timer & -15% DMG below 30% HP", COL_CYAN, false);
                }

                LinearLayout row2 = makeHorizontalCardsRow();
                LinearLayout mtr = addSectionBox(row2, "METER, HYPER DRIVE & STATUS", COL_CYAN, true);
                addBoxLine(mtr, String.format(Locale.US, "Start Stocks: %.1f%s (cap 5.0)   •   Start HD: %d%%",
                    sd.optInt("start_power_tenths", 0) / 10.0f, pwrBreak, sd.optInt("start_hd_pct", 0)), COL_TEXT, true);
                addBoxLine(mtr, String.format(Locale.US, "Power Gain: %d%%   •   HD Gain: %d%%   •   HD Drain Rate: %d%%",
                    sd.optInt("pwr_gain_pct", 100), sd.optInt("hd_gain_pct", 100), sd.optInt("hd_drain_pct", 100)), 0xFFCBD5E1, false);
                if (sd.optBoolean("sealed_ki", false)) {
                    addBoxLine(mtr, "Passive Meter Regen: HALTED by Curse: Sealed Ki", 0xFFF87171, false);
                } else {
                    addBoxLine(mtr, String.format(Locale.US, "Passive Regen: +%.2f Stocks/s & +%d%% HD/s",
                        sd.optInt("passive_pwr_tenths", 0) / 1000.0f, sd.optInt("passive_hd_pct", 0)), 0xFFCBD5E1, false);
                }
                if (sd.optInt("burn_per_hit", 0) > 0) {
                    addBoxLine(mtr, String.format(Locale.US, "Burn Infliction: +%d stack/hit (%d HP/s per stack, cap 5)",
                        sd.optInt("burn_per_hit", 0), sd.optInt("burn_dps_per_stack", 9)), 0xFFFB923C, false);
                }
                if (sd.optBoolean("chill_on_combo", false)) {
                    addBoxLine(mtr, "Diamond Chill: 3+ hit combo gives Foe -22% ATK & -35% Meter (4s)", COL_CYAN, false);
                }

                LinearLayout eco = addSectionBox(row2, "ECONOMY & ENEMY SCALING", COL_GOLD, true);
                addBoxLine(eco, String.format(Locale.US, "Coin Multiplier: %d%%%s", sd.optInt("coin_mul_pct", 100), coinBreak), COL_TEXT, true);
                addBoxLine(eco, String.format(Locale.US, "5+ Hit Combo Coins: +%d   •   Grandmaster Amp: %d%%   •   Shards Bonus: +%d%%",
                    sd.optInt("coins_per_5hit", 0), sd.optInt("amp_pct", 100), sd.optInt("cov_shard_pct", 0)), 0xFFCBD5E1, false);
                addBoxLine(eco, String.format(Locale.US, "Foe Base HP: %d   •   Foe ATK Scaling: %d%%",
                    sd.optInt("enemy_hp", 780), sd.optInt("enemy_atk_pct", 100)), 0xFFCBD5E1, false);
                if (sd.optInt("hp_drain_sec", 0) > 0) {
                    addBoxLine(eco, String.format(Locale.US, "Black Spiral Self-Drain: -%d HP/s in fights (stops at 1 HP)",
                        sd.optInt("hp_drain_sec", 0)), 0xFFF87171, false);
                }
            }

            // Active Buffs (Non-Curse Relics)
            LinearLayout relBox = addSectionBox(bodyBox, "ACTIVE BUFFS (RELICS & BOSS RELICS)", COL_EMERALD, false);
            int positiveCount = 0;
            if (owned != null) {
                for (int i = 0; i < owned.length(); i++) {
                    JSONObject r = owned.optJSONObject(i);
                    if (r == null || r.optBoolean("is_curse", false)) continue;
                    positiveCount++;
                    int rar = r.optInt("rarity", 0);
                    String cat = r.optString("cat", "");
                    addBoxLine(relBox, String.format(Locale.US, "[%s • %s] %s x%d",
                        rarityTag(rar), cat, r.optString("name"), r.optInt("stacks", 1)), rarityColor(rar), true);
                    String effNow = r.optString("effect_now", "");
                    if (!effNow.isEmpty()) addBoxLine(relBox, "   " + effNow, COL_CYAN, false);
                    String det = r.optString("detail", "");
                    if (!det.isEmpty()) addBoxLine(relBox, "   " + det, 0xFF94A3B8, false);
                }
            }
            if (positiveCount == 0) {
                addBoxLine(relBox, "No active Relics yet — draft Relics after battles or buy from Black Market.", 0xFF94A3B8, false);
            }
        }

        // Passive Crimson Altar Meta Blessings (visible both in-run and out-of-run!)
        LinearLayout metaBox = addSectionBox(bodyBox, "PASSIVE BLESSINGS (CRIMSON ALTAR META UPGRADES)", COL_GOLD, false);
        if (altar != null && altar.length() > 0) {
            for (int i = 0; i < altar.length(); i++) {
                JSONObject m = altar.optJSONObject(i);
                if (m == null) continue;
                addBoxLine(metaBox, String.format(Locale.US, "• %s (Rank %d/%d): %s",
                    m.optString("name"), m.optInt("lvl", 0), m.optInt("max", 5), m.optString("effect")),
                    0xFFFDE68A, false);
            }
        } else {
            addBoxLine(metaBox, "No Crimson Altar ranks unlocked yet — spend Soul Shards in Tab 1!", 0xFF94A3B8, false);
        }

        // Active Debuffs, Curses, Trade-offs & Threat Modifiers
        LinearLayout debBox = addSectionBox(bodyBox, "ACTIVE DEBUFFS, CURSES & THREAT MODIFIERS", 0xFFF87171, false);
        int dbCount = 0;
        if (debuffs != null) {
            for (int i = 0; i < debuffs.length(); i++) {
                JSONObject db = debuffs.optJSONObject(i);
                if (db == null) continue;
                dbCount++;
                String src = db.optString("source", "DEBUFF");
                int c = debuffColor(src);
                addBoxLine(debBox, "[" + src + "] " + db.optString("name"), c, true);
                addBoxLine(debBox, "   " + db.optString("effect"), 0xFFCBD5E1, false);
            }
        }
        if (sd != null) {
            if (sd.optInt("burn_active_stacks", 0) > 0) {
                dbCount++;
                addBoxLine(debBox, "[LIVE FOE STATUS] Burn x" + sd.optInt("burn_active_stacks", 0), 0xFFFB923C, true);
            }
            if (sd.optBoolean("chill_active", false)) {
                dbCount++;
                addBoxLine(debBox, "[LIVE FOE STATUS] Chilled (-22% Foe ATK, -35% Foe Meter Gain)", COL_CYAN, true);
            }
        }
        if (dbCount == 0) {
            addBoxLine(debBox, "Clean slate — no active Curses, Covenants, Relic penalties, or Foe Mutators.", COL_EMERALD, false);
        }
    }

    private void renderHub(JSONObject st) {
        boolean enabled = st.optBoolean("enabled", true);
        boolean active = st.optBoolean("active", false);

        LinearLayout tabRow = makeHorizontalCardsRow();
        addActionButton(tabRow, (hubTab == 0 ? "[*] " : "") + "Crimson Altar (Upgrades)",
            hubTab == 0 ? 0xFF7F1D1D : 0xFF1E293B, hubTabRun(0));
        addActionButton(tabRow, (hubTab == 1 ? "[*] " : "") + "Build, Buffs & Debuffs",
            hubTab == 1 ? 0xFF7F1D1D : 0xFF1E293B, hubTabRun(1));
        addActionButton(tabRow, (hubTab == 2 ? "[*] " : "") + "Mode & Records",
            hubTab == 2 ? 0xFF7F1D1D : 0xFF1E293B, hubTabRun(2));

        if (hubTab == 0) {
            int shards = st.optInt("shards", 0);
            JSONArray meta = st.optJSONArray("meta");
            if (meta != null) {
                LinearLayout r1 = makeHorizontalCardsRow();
                LinearLayout r2 = makeHorizontalCardsRow();
                for (int i = 0; i < meta.length(); i++) {
                    JSONObject m = meta.optJSONObject(i);
                    if (m == null) continue;
                    final int mid = m.optInt("id", i);
                    int lv = m.optInt("lvl", 0);
                    int mx = m.optInt("max", 5);
                    int cost = m.optInt("cost", 0);
                    boolean maxed = lv >= mx;
                    boolean canAfford = !maxed && shards >= cost;
                    String foot = maxed ? "MAXED OUT" : (cost + " Soul Shards" + (canAfford ? " (Tap to Upgrade)" : " (Need " + (cost - shards) + " more)"));
                    String mname = m.optString("name");
                    String mdesc = m.optString("desc");
                    Runnable pick = canAfford
                        ? confirmPickRun("CRIMSON ALTAR • RANK " + lv + "/" + mx, COL_GOLD,
                            mname, mdesc, "Permanent passive blessing for this run & all future runs.",
                            "Upgrade for " + cost + " Shards", 0xFFB45309, m.optJSONArray("stat_changes"),
                            ACT_BUY_META, mid, 0)
                        : noopRun();
                    addDetailedCard(i < 4 ? r1 : r2, "RANK " + lv + "/" + mx,
                        maxed ? COL_EMERALD : (canAfford ? COL_GOLD : COL_MUTED),
                        mname, mdesc,
                        "Persistent across all Crimson Trial runs.",
                        lv > 0 ? ("Active Rank Bonus: x" + lv) : "Not yet unlocked",
                        foot, true, !canAfford && !maxed, pick);
                }
            }
        } else if (hubTab == 1) {
            renderDetailedBuildAndStats(st);
        } else {
            TextView rec = new TextView(getContext());
            rec.setTextColor(COL_TEXT);
            rec.setTextSize(13);
            rec.setText(String.format(Locale.US,
                "HOW TO PLAY:\n1. Make sure Roguelike Mode is ON below.\n2. Open MISSION -> SURVIVAL in KOF XIII & pick any fighter.\n3. Draft Relics, pick branching Clash / Elite / 2v1 / Shop / Sanctuary / Anomaly nodes, unlock persistent Altar Blessings, and defeat Saiki & Evil Ash!\n\nLIFETIME RECORDS:\n• Runs Started: %d\n• Stage 15 Clears: %d\n• Best Stage Reached: %d\n• Record Single Combo: %d dmg\n• Current Soul Shards: %d",
                st.optInt("runs_played", 0), st.optInt("runs_cleared", 0),
                st.optInt("best_stage", 0), st.optInt("best_combo_dmg", 0), st.optInt("shards", 0)));
            rec.setPadding(px(6), px(6), px(6), px(10));
            bodyBox.addView(rec);
        }

        addActionButton(footerBar, enabled ? "Survival -> Roguelike: ON" : "Survival -> Vanilla: OFF",
            enabled ? 0xFF14532D : 0xFF475569, actRun(ACT_TOGGLE_ENABLED, enabled ? 0 : 1, 0));
        if (active) {
            boolean inBattle = st.optBoolean("in_battle", false);
            String saveLbl = inBattle
                ? (st.optBoolean("suspend_requested", false) ? "Checkpoint Saved (Quit Match)" : "Save Checkpoint & Suspend")
                : "Save & Exit Run";
            addActionButton(footerBar, saveLbl, 0xFF0F766E, actRun(ACT_SUSPEND_RUN, 0, 0));
            addActionButton(footerBar, "Abandon Run", 0xFF7F1D1D, actRun(ACT_ABANDON_RUN, 0, 0));
        }
        addActionButton(footerBar, "Close Hub (B)", 0xFF334155, actRun(ACT_CLOSE_MODAL, 0, 0));
    }

    private void dismissSelf(boolean wasHub) {
        if (closing) return;
        closing = true;
        host.onCrimsonClosed(wasHub);
    }

    // -----------------------------------------------------------------------
    // Full Physical Gamepad Navigation
    // -----------------------------------------------------------------------
    private void moveFocus(int delta) {
        if (navTargets.isEmpty()) return;
        focusIdx = (focusIdx + delta + navTargets.size()) % navTargets.size();
        updateFocusStyles();
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        if (e.getAction() != KeyEvent.ACTION_DOWN) return super.dispatchKeyEvent(e);
        int code = e.getKeyCode();
        int confirmKey = swapAbxy ? KeyEvent.KEYCODE_BUTTON_B : KeyEvent.KEYCODE_BUTTON_A;
        int backKey = swapAbxy ? KeyEvent.KEYCODE_BUTTON_A : KeyEvent.KEYCODE_BUTTON_B;

        if (code == KeyEvent.KEYCODE_DPAD_RIGHT || code == KeyEvent.KEYCODE_DPAD_DOWN) {
            if ((inspectingBuild || pendingConfirm != null) && code == KeyEvent.KEYCODE_DPAD_DOWN) {
                bodyScroll.smoothScrollBy(0, px(120));
            } else {
                moveFocus(1);
            }
            return true;
        }
        if (code == KeyEvent.KEYCODE_DPAD_LEFT || code == KeyEvent.KEYCODE_DPAD_UP) {
            if ((inspectingBuild || pendingConfirm != null) && code == KeyEvent.KEYCODE_DPAD_UP) {
                bodyScroll.smoothScrollBy(0, -px(120));
            } else {
                moveFocus(-1);
            }
            return true;
        }
        if (code == confirmKey || code == KeyEvent.KEYCODE_ENTER || code == KeyEvent.KEYCODE_DPAD_CENTER) {
            if (focusIdx >= 0 && focusIdx < navTargets.size()) {
                navTargets.get(focusIdx).onActivate.run();
            }
            return true;
        }
        if (code == backKey || code == KeyEvent.KEYCODE_BACK) {
            if (pendingConfirm != null) {
                pendingConfirm = null;
                focusIdx = savedFocusBeforeConfirm;
                refresh();
                return true;
            }
            if (inspectingBuild) {
                inspectingBuild = false;
                focusIdx = 0;
                refresh();
                return true;
            }
            if (currentModal == MODAL_HUB || currentModal == MODAL_GAMEOVER || currentModal == MODAL_STARTER || currentModal == MODAL_RESUME) {
                act(ACT_CLOSE_MODAL, 0, 0);
            } else if (currentModal == MODAL_SHOP) {
                act(ACT_LEAVE_SHOP, 0, 0);
            }
            return true;
        }
        if (code == KeyEvent.KEYCODE_BUTTON_L1) {
            if (currentModal == MODAL_HUB) { hubTab = (hubTab + 2) % 3; refresh(); return true; }
        }
        if (code == KeyEvent.KEYCODE_BUTTON_R1) {
            if (currentModal == MODAL_HUB) { hubTab = (hubTab + 1) % 3; refresh(); return true; }
        }
        return super.dispatchKeyEvent(e);
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent e) {
        if ((e.getSource() & InputDevice.SOURCE_JOYSTICK) != 0 && e.getAction() == MotionEvent.ACTION_MOVE) {
            float ax = e.getAxisValue(MotionEvent.AXIS_X);
            float ay = e.getAxisValue(MotionEvent.AXIS_Y);
            float hx = e.getAxisValue(MotionEvent.AXIS_HAT_X);
            float hy = e.getAxisValue(MotionEvent.AXIS_HAT_Y);

            if (ax > 0.55f && prevAxisX <= 0.55f) moveFocus(1);
            else if (ax < -0.55f && prevAxisX >= -0.55f) moveFocus(-1);
            else if (ay > 0.55f && prevAxisY <= 0.55f) moveFocus(1);
            else if (ay < -0.55f && prevAxisY >= -0.55f) moveFocus(-1);

            if (hx > 0.5f && prevHatX <= 0.5f) moveFocus(1);
            else if (hx < -0.5f && prevHatX >= -0.5f) moveFocus(-1);
            else if (hy > 0.5f && prevHatY <= 0.5f) moveFocus(1);
            else if (hy < -0.5f && prevHatY >= -0.5f) moveFocus(-1);

            prevAxisX = ax; prevAxisY = ay; prevHatX = hx; prevHatY = hy;
            return true;
        }
        return super.dispatchGenericMotionEvent(e);
    }
}
