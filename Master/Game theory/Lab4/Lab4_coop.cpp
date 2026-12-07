/*
 * Лабораторная работа 4.
 * Параллельное построение характеристической функции кооперативной игры
 * с трансферабельными выплатами на основе матричных (антагонистических) игр.
 *
 * Игра задаётся выигрышами H_i(x) каждого игрока i в каждом профиле x = (x_1..x_n).
 *
 *   v(S) = max_{x_S} min_{x_{I\S}} sum_{i in S} H_i(x)   для S != I
 *   v(I) = max_x sum_{i in I} H_i(x)
 *
 * Первая формула — значение антагонистической игры коалиции S против I\S
 * с матрицей M_S[x_S][x_{I\S}] = sum_{i in S} H_i(x). Значение считается
 * в смешанных стратегиях (через симплекс-метод), поэтому v(S) может быть дробным.
 *
 * Параллелизм: коалиции S (маски 1..2^n-1) раздаются процессам циклически:
 * коалицию S считает процесс S % P. Каждый процесс строит матрицы своих коалиций
 * и решает соответствующие матричные игры. Каждое значение v(S) вычисляется
 * ровно одним процессом, поэтому MPI_Allreduce с MPI_SUM собирает полный вектор v.
 *
 * Формат входного файла:
 *   n                    число игроков
 *   m_1 ... m_n          число стратегий каждого игрока
 *   H_1: prod(m) чисел   выигрыши игрока 1 по всем профилям
 *   ...
 *   H_n: prod(m) чисел
 * Профили перечисляются в порядке "последний игрок меняется быстрее всех":
 * индекс профиля p = ((x_1*m_2 + x_2)*m_3 + x_3)... .
 *
 * Сборка и запуск:
 *   mpiCC -o Lab4 Lab4_coop.cpp -lm
 *   mpirun -np 4 ./Lab4 game_ex31.txt
 *
 * Каждый процесс читает входной файл сам (файл маленький, общий каталог кластера).
 */
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <mpi.h>

#define MAXN 16      /* максимум игроков */
#define EPS 1e-9

static int n;                /* число игроков */
static int m[MAXN];          /* число стратегий каждого игрока */
static long N;               /* число профилей = prod(m) */
static double *H[MAXN];      /* H[i][p] — выигрыш игрока i в профиле p */
static int *digit;           /* digit[p*n + i] — стратегия игрока i в профиле p */

/* Аварийное завершение всех процессов с сообщением */
static void fail(int rank, const char *msg) {
    if (rank == 0) fprintf(stderr, "%s\n", msg);
    MPI_Abort(MPI_COMM_WORLD, 1);
}

/* Чтение игры из файла (каждый процесс читает сам) */
static void read_game(const char *fname, int rank) {
    FILE *f = fopen(fname, "r");
    if (!f) fail(rank, "Ошибка: не удаётся открыть входной файл");
    if (fscanf(f, "%d", &n) != 1 || n < 1 || n > MAXN)
        fail(rank, "Ошибка: число игроков n должно быть от 1 до 16");
    N = 1;
    for (int i = 0; i < n; i++) {
        if (fscanf(f, "%d", &m[i]) != 1 || m[i] < 1)
            fail(rank, "Ошибка: число стратегий игрока должно быть >= 1");
        N *= m[i];
    }
    for (int i = 0; i < n; i++) {
        H[i] = (double *)malloc((size_t)N * sizeof(double));
        for (long p = 0; p < N; p++)
            if (fscanf(f, "%lf", &H[i][p]) != 1)
                fail(rank, "Ошибка: в файле недостаточно значений выигрышей");
    }
    fclose(f);
}

/* Разложение индекса профиля на стратегии игроков */
static void build_digits(void) {
    digit = (int *)malloc((size_t)N * n * sizeof(int));
    for (long p = 0; p < N; p++) {
        long r = p;
        for (int i = n - 1; i >= 0; i--) {
            digit[p * n + i] = (int)(r % m[i]);
            r /= m[i];
        }
    }
}

/*
 * Значение матричной игры A (R строк, C столбцов), строки максимизирует первый игрок.
 *
 * Сдвигаем матрицу: B = A + c, где все элементы B >= 1. Значение B = значение A + c.
 * Для B значение находится через задачу:
 *     max sum_j y_j  при  sum_j B[i][j] * y_j <= 1 (для каждой строки i), y >= 0.
 * Её оптимум z* даёт значение игры B: val(B) = 1 / z*.
 * Допустимая точка y = 0 сразу известна, поэтому фаза 1 симплекс-метода не нужна.
 * Правило Бленда (первый подходящий столбец/строка) защищает от зацикливания.
 */
static double matrix_game_value(const double *A, int R, int C) {
    double mn = A[0];
    for (int k = 1; k < R * C; k++)
        if (A[k] < mn) mn = A[k];
    double c = 1.0 - mn;

    int W = C + R + 1;        /* столбцы: C переменных, R слаков, правая часть */
    int RHS = W - 1;
    int OBJ = R;              /* строка целевой функции */
    double *T = (double *)calloc((size_t)(R + 1) * W, sizeof(double));
    int *basis = (int *)malloc((size_t)R * sizeof(int));

    for (int i = 0; i < R; i++) {
        for (int j = 0; j < C; j++)
            T[i * W + j] = A[i * C + j] + c;
        T[i * W + C + i] = 1.0;     /* слак */
        T[i * W + RHS] = 1.0;
        basis[i] = C + i;
    }
    for (int j = 0; j < C; j++)
        T[OBJ * W + j] = -1.0;

    for (;;) {
        /* входящая переменная: первый столбец с отрицательным коэффициентом (Бленд) */
        int e = -1;
        for (int j = 0; j < RHS; j++)
            if (T[OBJ * W + j] < -EPS) { e = j; break; }
        if (e < 0) break;           /* оптимум */

        /* выходящая строка: минимальное отношение, при равенстве — меньший индекс базиса */
        int l = -1;
        double best = 0.0;
        for (int i = 0; i < R; i++) {
            double a = T[i * W + e];
            if (a > EPS) {
                double ratio = T[i * W + RHS] / a;
                if (l < 0 || ratio < best - EPS ||
                    (fabs(ratio - best) <= EPS && basis[i] < basis[l])) {
                    l = i;
                    best = ratio;
                }
            }
        }
        if (l < 0) {                /* невозможно, так как все B > 0 */
            fprintf(stderr, "Ошибка: задача не ограничена\n");
            MPI_Abort(MPI_COMM_WORLD, 2);
        }

        /* пивот */
        double piv = T[l * W + e];
        for (int j = 0; j < W; j++)
            T[l * W + j] /= piv;
        for (int i = 0; i <= R; i++) {
            if (i == l) continue;
            double f = T[i * W + e];
            if (f != 0.0)
                for (int j = 0; j < W; j++)
                    T[i * W + j] -= f * T[l * W + j];
        }
        basis[l] = e;
    }

    double z = T[OBJ * W + RHS];    /* оптимум z* */
    free(T);
    free(basis);
    return 1.0 / z - c;
}

/* v(S) для S != I: значение матричной игры коалиции S против I\S */
static double coalition_value(int mask) {
    int sizeS = 1, sizeT = 1;
    for (int i = 0; i < n; i++) {
        if ((mask >> i) & 1) sizeS *= m[i];
        else                 sizeT *= m[i];
    }

    /* M[rs][rt] = sum_{i in S} H_i(x), rs — индекс стратегии коалиции, rt — дополнения */
    double *A = (double *)malloc((size_t)sizeS * sizeT * sizeof(double));
    for (long p = 0; p < N; p++) {
        int rs = 0, rt = 0;
        double s = 0.0;
        for (int i = 0; i < n; i++) {
            int x = digit[p * n + i];
            if ((mask >> i) & 1) {
                rs = rs * m[i] + x;
                s += H[i][p];
            } else {
                rt = rt * m[i] + x;
            }
        }
        A[(size_t)rs * sizeT + rt] = s;
    }

    double v = matrix_game_value(A, sizeS, sizeT);
    free(A);
    return v;
}

/* v(I) = max_x sum_i H_i(x) */
static double grand_value(void) {
    double best = -1e300;
    for (long p = 0; p < N; p++) {
        double s = 0.0;
        for (int i = 0; i < n; i++) s += H[i][p];
        if (s > best) best = s;
    }
    return best;
}

/* Имя коалиции в виде {1,3} (игроки нумеруются с 1) */
static void coal_name(int S, char *buf) {
    int len = 0;
    len += sprintf(buf + len, "{");
    int first = 1;
    for (int i = 0; i < n; i++) {
        if ((S >> i) & 1) {
            len += sprintf(buf + len, first ? "%d" : ",%d", i + 1);
            first = 0;
        }
    }
    sprintf(buf + len, "}");
}

/* Проверка супераддитивности v(S)+v(K) <= v(S u K) для непересекающихся S, K */
static int count_superadditivity_violations(const double *v, int FULL) {
    int bad = 0;
    for (int S = 1; S <= FULL; S++) {
        int comp = FULL ^ S;
        for (int K = comp; K > 0; K = (K - 1) & comp) {
            if (S < K && v[S] + v[K] > v[S | K] + 1e-7)
                bad++;
        }
    }
    return bad;
}

int main(int argc, char **argv) {
    MPI_Init(&argc, &argv);
    int rank, P;
    MPI_Comm_rank(MPI_COMM_WORLD, &rank);
    MPI_Comm_size(MPI_COMM_WORLD, &P);

    if (argc < 2)
        fail(rank, "Использование: mpirun -np P ./Lab4 файл_игры.txt");

    read_game(argv[1], rank);
    build_digits();
    int FULL = (1 << n) - 1;

    if (rank == 0) {
        printf("Игроков: %d, стратегии: ", n);
        for (int i = 0; i < n; i++) printf("%d ", m[i]);
        printf("| профилей: %ld, процессов: %d\n", N, P);
    }

    MPI_Barrier(MPI_COMM_WORLD);
    double t0 = MPI_Wtime();

    /* Каждый процесс считает свои коалиции S (S % P == rank) */
    double *vloc = (double *)calloc((size_t)FULL + 1, sizeof(double));
    double *v = (double *)calloc((size_t)FULL + 1, sizeof(double));
    for (int S = 1; S <= FULL; S++) {
        if (S % P != rank) continue;
        vloc[S] = (S == FULL) ? grand_value() : coalition_value(S);
    }

    /* Каждое значение посчитано ровно одним процессом, остальные дают 0 */
    MPI_Allreduce(vloc, v, FULL + 1, MPI_DOUBLE, MPI_SUM, MPI_COMM_WORLD);
    double t1 = MPI_Wtime();

    if (rank == 0) {
        printf("\n%-16s %12s\n", "Коалиция S", "v(S)");
        char name[256];
        for (int S = 1; S <= FULL; S++) {
            coal_name(S, name);
            printf("%-16s %12.4f\n", name, v[S]);
        }

        int bad = count_superadditivity_violations(v, FULL);
        if (bad == 0)
            printf("\nСупераддитивность: выполняется\n");
        else
            printf("\nСупераддитивность: нарушена в %d парах коалиций\n", bad);

        printf("Время вычисления: %.6f с\n", t1 - t0);
    }

    free(vloc);
    free(v);
    MPI_Finalize();
    return 0;
}
