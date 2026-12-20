#include "inference.h"
#include <opencv2/imgproc.hpp>
#include <net.h>
#include <onnxruntime/onnxruntime_cxx_api.h>
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <vector>

namespace Pose {
namespace {
using People = std::vector<Person>;
using Point = cv::Point2d;
constexpr double Visible = 0.25;
constexpr bool Compact = std::string_view(POSE_PROFILE) == "compact";

struct Session {
    Ort::Session session;
    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    std::vector<Ort::AllocatedStringPtr> names;
    std::vector<const char*> inputs, outputs;
    static Ort::SessionOptions options() {
        Ort::SessionOptions value;
        value.SetIntraOpNumThreads(3).SetInterOpNumThreads(1);
        return value;
    }
    Session(Ort::Env& env, const std::string& model)
        : session(env, std::filesystem::path(model + ".onnx").c_str(), options()) {
        Ort::AllocatorWithDefaultOptions allocator;
        for (size_t i = 0; i < session.GetInputCount(); ++i)
            inputs.push_back(names.emplace_back(session.GetInputNameAllocated(i, allocator)).get());
        for (size_t i = 0; i < session.GetOutputCount(); ++i)
            outputs.push_back(names.emplace_back(session.GetOutputNameAllocated(i, allocator)).get());
    }
    Ort::Value tensor(float* data, int c, int h, int w) {
        const int64_t shape[] = {1, c, h, w};
        return Ort::Value::CreateTensor<float>(memory, data, size_t(c)*h*w, shape, 4);
    }
    std::vector<Ort::Value> run(const Ort::Value* values) {
        return session.Run(Ort::RunOptions{}, inputs.data(), values, inputs.size(), outputs.data(), outputs.size());
    }
};

struct Detector {
    ncnn::Net net;
    Session post;
    bool rtmo;
    Detector(Ort::Env& env, int device, const std::string& name) : post(env, name), rtmo(name.starts_with("rtmo")) {
        net.opt.use_vulkan_compute = device >= 0;
        net.opt.use_cooperative_matrix = false; // На Intel DG2 возможен VK_ERROR_DEVICE_LOST.
        net.opt.use_fp16_arithmetic = false;
        net.opt.num_threads = 4;
        if (device >= 0) net.set_vulkan_device(device);
        if (net.load_param((name + ".param").c_str()) || net.load_model((name + ".bin").c_str()))
            throw std::runtime_error("Cannot load " + name);
        if (device >= 0 && !net.opt.use_vulkan_compute) throw std::runtime_error("Vulkan disabled for " + name);
        if (post.inputs.size() != (rtmo ? 8 : 9) || post.outputs.size() != (rtmo ? 2 : 1))
            throw std::runtime_error("Unexpected outputs in " + name);
    }

    People run(const cv::Mat& canvas) {
        ncnn::Mat input;
        if (rtmo) {
            input.create(320, 320, 12);
            for (int c = 0; c < 12; ++c) {
                float* dst = input.channel(c);
                for (int y = 0; y < 320; ++y) {
                    const auto* row = canvas.ptr(2*y + (c/3)%2) + (c/6)*3 + c%3;
                    for (int x = 0; x < 320; ++x) *dst++ = row[6*x];
                }
            }
        } else {
            input = ncnn::Mat::from_pixels(canvas.data, ncnn::Mat::PIXEL_BGR2RGB, 640, 640);
            const float norm[] = {1.f/255, 1.f/255, 1.f/255};
            input.substract_mean_normalize(nullptr, norm);
        }
        auto ex = net.create_extractor();
        if (ex.input("in0", input)) throw std::runtime_error("Detector input failed");
        std::vector<ncnn::Mat> maps(post.inputs.size());
        std::vector<Ort::Value> values;
        for (size_t i = 0; i < maps.size(); ++i) {
            auto& m = maps[i];
            if (ex.extract(("out" + std::to_string(i)).c_str(), m) || m.empty() || m.dims != 3 || m.elemsize != sizeof(float)
                || m.cstep != size_t(m.w * m.h)) throw std::runtime_error("Invalid detector feature map " + std::to_string(i));
            values.push_back(post.tensor(m, m.c, m.h, m.w));
        }
        auto out = post.run(values.data());
        const auto shape = out[0].GetTensorTypeAndShapeInfo().GetShape();
        const int stride = rtmo ? 5 : 57;
        if (shape.size() != 3 || shape[0] != 1 || shape[2] != stride ||
            (rtmo && out[1].GetTensorTypeAndShapeInfo().GetElementCount() != size_t(shape[1]*51)))
            throw std::runtime_error("Invalid pose decoder output");
        People result;
        const double factor = rtmo ? 1 : 640; // YOLO делит на 640 и координаты, и visibility.
        for (int i = 0; i < shape[1]; ++i) {
            auto* row = out[0].GetTensorData<float>() + stride*i;
            if (!(row[4] >= .22f)) continue;
            Person p;
            p.score = row[4];
            p.height = (row[3]-row[1])*factor;
            p.center = Point(row[0]+row[2], row[1]+row[3]) * (.5*factor);
            if (!(p.height > 8 && p.height < 1600)) continue;
            const auto* points = rtmo ? out[1].GetTensorData<float>() + 51*i : row + 6;
            for (int j = 0; j < 17; ++j) {
                auto& joint = p.body[std::max(0, j-4)];
                const Point uv(points[3*j]*factor, points[3*j+1]*factor);
                const double conf = points[3*j+2]*factor;
                if (conf > joint.confidence && std::isfinite(uv.x) && std::isfinite(uv.y))
                    joint = {uv, std::min(1., conf)};
            }
            result.push_back(p);
        }
        return result;
    }

    void detect(const Images& frames, int a, int b, std::array<People, Views>& result) {
        cv::Mat canvas(640, 640, CV_8UC3, cv::Scalar::all(114));
        cv::Rect fields[Views];
        for (int i : {a, b}) {
            if (i < 0) continue;
            const auto& src = frames[i];
            const bool tall = src.rows > src.cols;
            double scale = 640. / std::max(src.cols, src.rows);
            if (b >= 0) scale = std::min(scale, 312. / std::min(src.cols, src.rows));
            const int w = std::max(1, cvRound(src.cols*scale)), h = std::max(1, cvRound(src.rows*scale));
            int x = (640-w)/2, y = (640-h)/2;
            if (b >= 0) (tall ? x : y) = i == a ? 0 : 328;
            else if (rtmo) x = y = 0;
            fields[i] = {x, y, w, h};
            cv::resize(src, canvas(fields[i]), {w, h});
        }
        for (auto p : run(canvas)) {
            for (int i : {a, b}) {
                if (i < 0) continue;
                const cv::Rect2d field = fields[i];
                if (!field.contains(p.center)) continue;
                const auto& f = frames[i];
                auto restore = [&](Point pt) { return Point((pt.x-field.x)*f.cols/field.width, (pt.y-field.y)*f.rows/field.height); };
                p.center = restore(p.center);
                p.height *= f.rows/field.height;
                for (auto& j : p.body) {
                    if (!field.contains(j.uv)) j.confidence = 0;
                    j.uv = restore(j.uv);
                }
                result[i].push_back(p);
                break;
            }
        }
    }
};

double distance(const Person& a, const Person& b, Point motion = {}) {
    double sum = 0, total = 0;
    for (size_t i = 0; i < a.body.size(); ++i) {
        const auto& x = a.body[i];
        const auto& y = b.body[i];
        double w = .08 + std::min(x.confidence, y.confidence);
        sum += w * cv::norm(x.uv + motion - y.uv);
        total += w;
    }
    return (sum / total + .08 * std::abs(a.height-b.height)) * 2 / (a.height+b.height);
}

void merge(People& first, People& other) {
    std::vector<std::tuple<double, size_t, size_t>> pairs;
    for (size_t i = 0; i < first.size(); ++i)
        for (size_t j = 0; j < other.size(); ++j)
            pairs.emplace_back(distance(first[i], other[j]), i, j);
    std::sort(pairs.begin(), pairs.end());
    std::vector<bool> used(first.size());
    for (auto [cost, i, j] : pairs) {
        if (cost > .15) break;
        auto& a = first[i];
        auto& b = other[j];
        if (used[i] || !b.score) continue;
        used[i] = true;
        a.score = std::max(a.score, b.score);
        b.score = 0;
        for (int k = 0; k < 13; ++k) {
            auto& x = a.body[k];
            const auto& y = b.body[k];
            const auto d = cv::norm(x.uv - y.uv)*2/(a.height+b.height);
            if (d < .10 && x.confidence + y.confidence > 0) {
                x.uv += (y.uv-x.uv)*(y.confidence/(x.confidence+y.confidence));
                x.confidence = std::max(x.confidence, y.confidence);
            } else if (d < .20 && y.confidence > x.confidence+.18) x = y;
        }
    }
    for (const auto& p : other) if (p.score >= .4) first.push_back(p);
}

struct Track {
    Person last;
    double time = -10;
    Point velocity;
};

Pair track(std::array<Track, 2>& tracks, People& people, double time, const cv::Mat& image) {
    Pair result{};
    for (auto& p : people) {
        const int r = std::max(1, int(p.height*.07));
        const cv::Rect region = cv::Rect(int(p.center.x)-r, int(p.center.y)-r, r*2, r*2) & cv::Rect({}, image.size());
        p.color = cv::mean(image(region));
    }
    auto rank = [&](const Person& p) {
        const double center = cv::norm(p.center-Point(image.cols*.5, image.rows*.5));
        return p.height*(.4+p.score)/(1+center/image.cols);
    };
    std::sort(people.begin(), people.end(), [&](const Person& a, const Person& b) { return rank(a) > rank(b); });
    std::vector<std::tuple<double,int,size_t>> choices;
    for (int i = 0; i < 2; ++i) {
        auto& t = tracks[i];
        double dt = time - t.time;
        if (dt <= 0 || dt > .9) { t = {}; continue; }
        for (size_t j = 0; j < people.size(); ++j) {
            auto& p = people[j];
            double d = distance(t.last, p, t.velocity*std::min(dt,.2)) + cv::norm(t.last.color-p.color)*.0008;
            if (d < .32+dt*.45) choices.emplace_back(d,i,j);
        }
    }
    std::sort(choices.begin(), choices.end());
    auto assign = [&](int i, Person& p) {
        auto& t = tracks[i];
        if (t.last.score) t.velocity = t.velocity*.4 + (p.center-t.last.center)*(.6/std::max(.01,time-t.time));
        t.time = time;
        result[i] = t.last = p;
        p.score = 0;
    };
    for (auto [d,i,j] : choices) if (!result[i].score && people[j].score) assign(i,people[j]);
    for (int i = 0; i < 2; ++i) {
        if (result[i].score || (tracks[i].last.score && time-tracks[i].time < .25)) continue;
        for (auto& p : people) if (p.score) { tracks[i] = {}; assign(i,p); break; }
    }
    return result;
}
}

struct Inference::Models {
    Ort::Env env{ORT_LOGGING_LEVEL_WARNING, "pose"};
    Detector rtmo;
    std::unique_ptr<Detector> yolo;
    Session heavy{env, "pose-heavy"};
    std::array<std::array<Track, 2>, Views> tracks{};
    explicit Models(int device) : rtmo(env, device, Compact ? "rtmo-s" : "rtmo-l") {
        if (!Compact) yolo = std::make_unique<Detector>(env, device, "yolo26x-pose");
    }
};

Inference::Inference(int device) : models(std::make_unique<Models>(device)) {}
Inference::~Inference() = default;

Observations Inference::detect(const Images& frames, double seconds, bool reset) {
    auto& m = *models;
    if (reset) m.tracks = {};
    std::array<People, Views> poses, second;
    int pending[] = {-1,-1};
    for (int i = 0; i < Views; ++i) {
        const auto& f = frames[i];
        if (f.empty()) continue;
        if (Compact && std::max(f.rows,f.cols) >= 1.5*std::min(f.rows,f.cols)) {
            int& first = pending[f.rows > f.cols];
            if (first < 0) first = i;
            else { m.rtmo.detect(frames, first, i, poses); first = -1; }
        } else {
            m.rtmo.detect(frames, i, -1, poses);
            if (m.yolo) {
                m.yolo->detect(frames, i, -1, second);
                merge(poses[i], second[i]);
            }
        }
    }
    for (int i : pending) if (i >= 0) m.rtmo.detect(frames, i, -1, poses);
    Observations result{};
    for (int i = 0; i < Views; ++i)
        if (!frames[i].empty()) result[i] = track(m.tracks[i], poses[i], seconds, frames[i]);
    return result;
}

std::array<double, 13> Inference::depth(const cv::Mat& image, const Person& p) {
    const auto& body = p.body;
    Point center = (body[7].uv+body[8].uv)*.5;
    Point axis = center - (body[1].uv+body[2].uv)*.5;
    if (body[7].confidence + body[8].confidence < Visible) { center = p.center; axis = {0, 1}; }
    if (cv::norm(axis) > 1) axis /= cv::norm(axis);
    else axis = {0,1};
    double extent = 0;
    for (auto& j : body) if (j.confidence >= Visible) extent = std::max(extent, cv::norm(j.uv-center));
    const double s = std::clamp(extent*2.5, p.height*1.05, p.height*1.6)/256;
    cv::Matx23d transform(axis.y*s, axis.x*s, center.x-(axis.y+axis.x)*128*s,
                         -axis.x*s, axis.y*s, center.y-(axis.y-axis.x)*128*s);
    cv::Mat crop;
    cv::warpAffine(image,crop,transform,{256,256},cv::WARP_INVERSE_MAP | cv::INTER_LINEAR);
    auto rgb = ncnn::Mat::from_pixels(crop.data, ncnn::Mat::PIXEL_BGR2RGB, 256, 256);
    const float norm[] = {1.f/255, 1.f/255, 1.f/255};
    rgb.substract_mean_normalize(nullptr, norm);
    auto& session = models->heavy;
    auto input = session.tensor(rgb,3,256,256);
    auto values = session.run(&input);
    if (values.size() != 2 || values[0].GetTensorTypeAndShapeInfo().GetElementCount() != 1 ||
        values[1].GetTensorTypeAndShapeInfo().GetElementCount() != 117)
        throw std::runtime_error("Invalid Pose Heavy output");
    std::array<double, 13> depth{};
    const auto* world = values.at(1).GetTensorData<float>();
    const int indices[] = {7,11,12,13,14,15,16,23,24,25,26,27,28};
    const double root = (world[23*3+2]+world[24*3+2])*.5;
    const auto confidence = *values[0].GetTensorData<float>();
    if (confidence >= .4) for (int j=0; j<13; ++j) {
        const double z = j ? world[indices[j]*3+2] : (world[7*3+2]+world[8*3+2])*.5;
        depth[j] = std::clamp(z-root,-1.3,1.3);
    }
    return depth;
}
}
