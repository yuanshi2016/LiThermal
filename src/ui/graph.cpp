#include <my_main.h>
#include <algorithm>

static lv_obj_t *chart;
static lv_chart_series_t *lowSeries, *highSeries;
static lv_timer_t *chartTimer;
static bool lastPointValid = false;

static void addGap()
{
    lv_chart_set_next_value(chart, lowSeries, LV_CHART_POINT_NONE);
    lv_chart_set_next_value(chart, highSeries, LV_CHART_POINT_NONE);
    lastPointValid = false;
}

static void updateChart(lv_timer_t *)
{
    static uint32_t lastSequence = 0;
    const auto &sample = uiTemperature;
    if (!globalSettings.enableGraph)
        return;

    if (sample.status(monotonicMs(), sample.session) != TemperatureState::Valid)
    {
        addGap();
        return;
    }
    if (lastSequence == sample.sequence)
        return;
    lastSequence = sample.sequence;
    // Signed tenths of a degree fit lv_coord_t, including sub-zero readings.
    lv_coord_t low = lroundf(sample.value.minTemperature * 10);
    lv_coord_t high = lroundf(sample.value.maxTemperature * 10);
    lv_chart_set_next_value(chart, lowSeries, low);
    lv_chart_set_next_value(chart, highSeries, high);
    lastPointValid = true;

    for (auto *series : {lowSeries, highSeries})
    {
        auto *points = lv_chart_get_y_array(chart, series);
        for (int i = 0; i < lv_chart_get_point_count(chart); ++i)
        {
            if (points[i] == LV_CHART_POINT_NONE)
                continue;
            low = std::min(low, points[i]);
            high = std::max(high, points[i]);
        }
    }
    lv_chart_set_range(chart, LV_CHART_AXIS_PRIMARY_Y, low - 5, high + 5);
}

static MyCard card;
#define CARD_SIZE_SMALL_WIDTH 120
#define CARD_SIZE_LARGE_WIDTH 240
#define CARD_SIZE_HEIGHT 120

#define GRAPH_SIZE_SMALL false
#define GRAPH_SIZE_LAEGE true
static bool is_showed = false;
static bool hidden_by_view = false;
static bool graphCovered()
{
    // The display sampler stops in the menus. Let one break mark the gap
    // without scrolling a full graph of empty points over the user's history.
    return (current_mode != MODE_MAINPAGE && current_mode != MODE_CAMERA_SETTINGS) ||
           HAL::screenBlank();
}
static int graph_hide_pos[4][2] = {
    {-260, 10},
    {330, 10},
    {330, 240 - CARD_SIZE_HEIGHT - 10},
    {-260, 240 - CARD_SIZE_HEIGHT - 10},
};

static void setGraphPosition(int new_pos)
{
    int x, y;
    if (globalSettings.graphSize == GRAPH_SIZE_SMALL)
    {
        if (new_pos == 1 || new_pos == 2)
            x = 320 - CARD_SIZE_SMALL_WIDTH - 10;
        else
            x = 10;
    }
    else
    {
        if (new_pos == 1 || new_pos == 2)
            x = 320 - CARD_SIZE_LARGE_WIDTH - 10;
        else
            x = 10;
    }
    if (new_pos == 2 || new_pos == 3)
        y = 240 - CARD_SIZE_HEIGHT - 10;
    else
        y = 10;
    card.move(x, y);
}

static void hideGraph(int delay = 0)
{
    lv_anim_move(card.obj, graph_hide_pos[globalSettings.graphPos][0], graph_hide_pos[globalSettings.graphPos][1], MY_MOVE_ANIM_DEFAULT_TIME, delay);
    lv_obj_fade_out(card.obj, 500, delay);
    is_showed = false;
}

static void showGraph()
{
    card.move(graph_hide_pos[globalSettings.graphPos][0], graph_hide_pos[globalSettings.graphPos][1], false);
    setGraphPosition(globalSettings.graphPos);
    lv_obj_fade_in(card.obj, 500, 0);
    is_showed = true;
}

static void resizeGraph(bool new_graph_size)
{
    int w;
    if (new_graph_size == GRAPH_SIZE_LAEGE)
        w = CARD_SIZE_LARGE_WIDTH;
    else
        w = CARD_SIZE_SMALL_WIDTH;
    lv_anim_size(card.obj, w, CARD_SIZE_HEIGHT);
    lv_anim_size(chart, w, CARD_SIZE_HEIGHT);
}
const int graph_data_interval_table[7] = {
    40,
    100,
    500,
    1000,
    2000,
    5000,
    10000,
};

void widget_graph_updateSettings()
{
    if (hidden_by_view || graphCovered())
    {
        lv_timer_pause(chartTimer);
        return;
    }
    resizeGraph(globalSettings.graphSize);
    if (is_showed == false && globalSettings.enableGraph)
        showGraph();
    else if (is_showed == true && globalSettings.enableGraph == 0)
        hideGraph();
    lv_timer_set_period(chartTimer, graph_data_interval_table[globalSettings.graphRefreshInterval]);
    if (is_showed)
    {
        setGraphPosition(globalSettings.graphPos);
        lv_timer_resume(chartTimer);
    }
    else
        lv_timer_pause(chartTimer);
}

void widget_graph_create()
{
    card.create(lv_scr_act(), 10, 10, CARD_SIZE_SMALL_WIDTH, CARD_SIZE_HEIGHT);
    lv_obj_set_style_pad_all(card.obj, 0, 0);
    lv_obj_set_style_bg_opa(card.obj, 192, 0);
    lv_obj_clear_flag(card.obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_clip_corner(card.obj, true, 0);
    chart = lv_chart_create(card.obj);
    lv_chart_set_update_mode(chart, LV_CHART_UPDATE_MODE_SHIFT);
    lv_chart_set_point_count(chart, CARD_SIZE_LARGE_WIDTH);
    lv_chart_set_type(chart, LV_CHART_TYPE_LINE);
    lv_obj_set_style_line_width(chart, 1, LV_PART_ITEMS);
    lv_obj_set_style_bg_opa(chart, 0, 0);
    lv_obj_set_style_border_width(chart, 0, 0);
    lv_obj_set_style_opa(chart, LV_OPA_0, LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(chart, 0, 0);
    lv_obj_clear_flag(chart, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_center(chart);
    lowSeries = lv_chart_add_series(chart, lv_palette_main(LV_PALETTE_BLUE), LV_CHART_AXIS_PRIMARY_Y);
    highSeries = lv_chart_add_series(chart, lv_palette_main(LV_PALETTE_RED), LV_CHART_AXIS_PRIMARY_Y);
    lv_chart_set_all_value(chart, lowSeries, LV_CHART_POINT_NONE);
    lv_chart_set_all_value(chart, highSeries, LV_CHART_POINT_NONE);
    chartTimer = lv_timer_create(updateChart, graph_data_interval_table[globalSettings.graphRefreshInterval], nullptr);
    lv_obj_set_size(chart, CARD_SIZE_SMALL_WIDTH, CARD_SIZE_HEIGHT);
    card.move(graph_hide_pos[globalSettings.graphPos][0], graph_hide_pos[globalSettings.graphPos][1], false);
    card.show(CARD_ANIM_NONE);
}

void widget_graph_check_visibility()
{
    // Even a short drop between two slow chart ticks must break the line.
    if (lastPointValid && uiTemperature.state != TemperatureState::Valid)
        addGap();
    const bool hidden = graphCovered();
    if (hidden_by_view && !hidden)
    {
        hidden_by_view = false;
        widget_graph_updateSettings();
    }
    if (!hidden_by_view && hidden)
    {
        lv_timer_pause(chartTimer);
        if (is_showed)
            hideGraph(HAL::screenBlank() ? 0 : 200);
        hidden_by_view = true;
    }
}
